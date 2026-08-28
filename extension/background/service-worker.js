// siphon -- Chrome extension service worker.
//
// Two jobs, and the second is the interesting one:
//
//   1. Intercept downloads and hand them to siphond.
//   2. Hand over the request context the browser was *actually* going to send,
//      so the download works outside the browser.
//
// The second is why authenticated downloads work here and did not in the
// predecessor. That one read the cookie jar and reconstructed a plausible
// request; this one captures the real header list from the request Chrome was
// about to make -- Cookie, Authorization, User-Agent, Referer and the rest --
// and replays it verbatim. A reconstruction is a guess, and a guess against a
// site that checks Referer or a bearer token is a 403.

const HOST_ID = "com.siphon.host";

// --- protocol ---------------------------------------------------------------
// Must match proto/siphon_proto.h. The daemon compares this for exact equality
// and names whichever half is out of date.
const PROTOCOL = 190;               // 1.9.0, packed major*100 + minor*10 + patch
const FEATURE = {
  HttpDownload: 0, Resume: 1, DynamicSegments: 2, HeaderReplay: 3,
  SpeedLimit: 4, Persistence: 5, CredentialRefresh: 6, CategoryFolders: 7,
  CategoryRules: 8, MediaDownload: 9, RetrySurvival: 10, PushedBytes: 11,
  Mirrors: 12, ClearFinished: 13, Reveal: 14,
};

// The states a task can be in and be done with. The daemon owns this list --
// `clear` decides for itself which tasks it takes -- and this copy exists only
// so the popup can say whether there is anything to clear, and so the fallback
// below can do the same job against a daemon too old to have the verb.
const FINISHED_STATES = new Set(["completed", "failed", "cancelled"]);

// Written by scripts/pack-extension.sh from scripts/version.sh; the fallback is
// the "this build does not know what it is" sentinel, never a plausible number.
const BUILD = 0;

// ---------------------------------------------------------------------------
// The native messaging port
//
// connectNative, not sendNativeMessage: a persistent port is what lets siphond
// push progress instead of being polled, and Chrome keeps the service worker
// alive while one is open (Chrome 105+). The predecessor used the one-shot
// form, which spawns a process per message and cannot push anything -- hence
// its once-a-minute alarm just to draw a badge number.
// ---------------------------------------------------------------------------
let port = null;
let daemon = null;              // what the daemon said in its ping reply
let nextId = 1;
const pending = new Map();      // request id -> {resolve, reject}
const tasks = new Map();        // task id -> last known state, for the badge

function connect() {
  if (port) return port;
  try {
    port = chrome.runtime.connectNative(HOST_ID);
  } catch (e) {
    console.warn("siphon: cannot start the native host:", e);
    port = null;
    return null;
  }

  port.onMessage.addListener(onNativeMessage);
  port.onDisconnect.addListener(() => {
    const why = chrome.runtime.lastError?.message ?? "port closed";
    console.warn("siphon: native host disconnected:", why);
    port = null;
    daemon = null;
    // Every in-flight request dies with the port. Rejecting them is what turns
    // "the daemon went away" into an error a caller can show, instead of a
    // promise that never settles.
    for (const { reject } of pending.values()) reject(new Error(why));
    pending.clear();
    updateBadge();
  });

  handshake();
  return port;
}

function onNativeMessage(message) {
  if (!message || typeof message !== "object") return;

  // A reply carries the id we sent. Anything without one is an unsolicited
  // push -- progress or a state change -- and must not be mistaken for the
  // answer to whatever happens to be outstanding.
  if (message.id !== undefined && message.id !== null && pending.has(message.id)) {
    const { resolve } = pending.get(message.id);
    pending.delete(message.id);
    resolve(message);
    return;
  }

  if (message.type === "progress") {
    for (const t of message.tasks ?? []) tasks.set(t.id, t);
    updateBadge();
  } else if (message.type === "task") {
    const known = tasks.get(message.id) ?? { id: message.id };
    known.state = message.state;
    if (message.error) known.error = message.error;
    tasks.set(message.id, known);
    onTaskStateChanged(known);
    updateBadge();
  } else if (message.type === "task-gone") {
    // Removed by another client -- a `siphon clear` from a shell, or the
    // desktop app. The badge counts what this map holds, so a task left in it
    // is one this popup would keep drawing.
    for (const id of message.ids ?? []) tasks.delete(id);
    updateBadge();
  } else if (message.connected === false) {
    // siphon-host could not reach siphond and said so rather than just closing.
    console.warn("siphon:", message.error);
  }
}

function send(request) {
  return new Promise((resolve, reject) => {
    const p = connect();
    if (!p) {
      reject(new Error("siphond is not reachable"));
      return;
    }
    const id = nextId++;
    pending.set(id, { resolve, reject });
    try {
      p.postMessage({ ...request, id });
    } catch (e) {
      pending.delete(id);
      reject(e);
      return;
    }
    // Without this a dropped reply leaks an entry and a promise forever.
    setTimeout(() => {
      if (pending.has(id)) {
        pending.delete(id);
        reject(new Error("siphond did not answer"));
      }
    }, 15000);
  });
}

async function handshake() {
  try {
    const reply = await send({ type: "ping", client: "extension",
                               build: BUILD, protocol: PROTOCOL });
    daemon = reply;
    if (reply.mismatch) {
      console.warn("siphon:", reply.mismatch);
      notify("siphon — versions disagree", reply.mismatch);
    }
    // Subscribing is what makes progress arrive without polling.
    await send({ type: "subscribe" });
    updateMediaMenu();
    await refreshRestoredCredentials();
  } catch (e) {
    console.warn("siphon: handshake failed:", e.message);
  }
}

// ---------------------------------------------------------------------------
// Re-supplying credentials after a daemon restart
//
// siphond keeps the task list across a restart and deliberately drops the
// session that went with it -- a bearer token sitting in ~/.local/state outlives
// the session that issued it by months. So a restored authenticated download
// would 401 the moment anyone resumed it, and the daemon cannot fix that: the
// browser is the only thing that still has a session.
//
// It flags those tasks instead, and this hands them a fresh context. The cookies
// come from the live jar rather than from the capture LRU, which is both simpler
// and more correct -- the capture is at most five minutes old and the daemon may
// have been down for a week, so the browser's current cookies are the ones that
// still work. An Authorization header cannot be recovered this way; that task
// stays flagged and says so.
// ---------------------------------------------------------------------------
async function refreshRestoredCredentials() {
  if (!daemonHasFeature(FEATURE.CredentialRefresh)) return;

  let reply;
  try {
    reply = await send({ type: "list" });
  } catch (e) {
    console.warn("siphon: cannot list tasks:", e.message);
    return;
  }
  const stale = (reply.tasks ?? []).filter((t) => t.needs_credentials);
  if (stale.length === 0) return;

  let fixed = 0;
  for (const task of stale) {
    try {
      const cookies = await cookiesFor(task.url);
      const headers = contextFor(task.url);
      if (cookies.length === 0 && headers.length === 0) continue;
      const answer = await send({
        type: "credentials", task: task.id, headers, cookies,
      });
      if (answer.ok && !answer.needs_credentials) fixed++;
    } catch (e) {
      console.warn("siphon: cannot re-supply task", task.id, e.message);
    }
  }

  if (fixed > 0) {
    notify("siphon",
      `${fixed} restored download${fixed === 1 ? "" : "s"} can be resumed again.`);
  }
}

function daemonHasFeature(feature) {
  return daemon ? feature < (daemon.features ?? 0) : false;
}

// Whether this daemon can actually run yt-dlp. Not a feature id: the protocol
// carries media tasks either way, and what this answers is whether the machine
// siphond is on has the program. A daemon that speaks the verb and would refuse
// every use of it is exactly the case a feature bit gets wrong.
function daemonHasMedia() {
  return daemonHasFeature(FEATURE.MediaDownload) && daemon?.media === true;
}

// Whether siphond can show a file in the desktop's file manager. Only siphond
// can: an extension has no way to open one, which is the whole reason this is a
// round trip and not a link. Feature-gated rather than version-gated so an older
// daemon gets no clickable filename instead of an error nobody asked for.
function canReveal() {
  return daemonHasFeature(FEATURE.Reveal);
}

// Forget every finished task. Against a daemon that has the verb this is one
// request and the daemon decides what "finished" means; against an older one it
// is the same job done from here.
//
// The fallback works from a list fetched *now*, not from whatever the popup last
// drew: a download that finished a second ago belongs in the sweep, and one that
// is still running must not be removed because a stale row said it was done.
async function clearFinished() {
  if (daemonHasFeature(FEATURE.ClearFinished)) {
    const reply = await send({ type: "clear" });
    if (!reply.ok) throw new Error(reply.error ?? "siphond would not clear the list");
    const removed = reply.removed ?? [];
    for (const id of removed) tasks.delete(id);
    return removed.length;
  }

  const listing = await send({ type: "list" });
  const finished = (listing.tasks ?? []).filter((t) => FINISHED_STATES.has(t.state));
  let cleared = 0;
  for (const task of finished) {
    const reply = await send({ type: "remove", task: task.id });
    if (reply.ok) {
      tasks.delete(task.id);
      cleared += 1;
    }
  }
  return cleared;
}

// Hidden rather than shown-and-refused. Offering "Download media" on a machine
// with no yt-dlp teaches people that siphon is broken, which is a worse outcome
// than not offering it.
function updateMediaMenu() {
  chrome.contextMenus.update("siphon-media", { visible: daemonHasMedia() },
                             () => void chrome.runtime.lastError);
}

// ---------------------------------------------------------------------------
// Request-context capture
//
// onSendHeaders fires with the exact final header list, after everything
// Chrome and every other extension has done to it. `extraHeaders` is not
// optional: without it Chrome withholds Cookie and Authorization (since
// Chrome 72), which are the two that matter most.
//
// The store is memory-only and bounded. It holds session cookies and bearer
// tokens, so it is never written to disk, never logged, and dropped wholesale
// when the port closes.
// ---------------------------------------------------------------------------
const CAPTURE_MAX = 300;
const CAPTURE_TTL_MS = 5 * 60 * 1000;
const captured = new Map();     // url -> { headers: [{name, value}], at }

// Headers Chrome sets per-connection or that describe a request we are not
// making. Sending our own is correct; replaying the browser's is not.
const SKIP_HEADERS = new Set([
  "host", "connection", "keep-alive", "proxy-connection",
  "content-length", "transfer-encoding", "upgrade",
  "accept-encoding",   // the engine requires identity; see download.cpp
  "range", "if-range",
]);

function rememberRequest(details) {
  if (!details.requestHeaders || details.method !== "GET") return;

  const headers = details.requestHeaders
    .filter((h) => h.value !== undefined && !SKIP_HEADERS.has(h.name.toLowerCase()))
    .map((h) => ({ name: h.name, value: h.value }));
  if (headers.length === 0) return;

  captured.set(details.url, { headers, at: Date.now() });

  // Bounded by age first, then by count. A Map iterates in insertion order, so
  // the first key is the oldest.
  const cutoff = Date.now() - CAPTURE_TTL_MS;
  for (const [url, entry] of captured) {
    if (entry.at >= cutoff) break;
    captured.delete(url);
  }
  while (captured.size > CAPTURE_MAX) captured.delete(captured.keys().next().value);
}

chrome.webRequest.onSendHeaders.addListener(
  rememberRequest,
  { urls: ["<all_urls>"] },
  ["requestHeaders", "extraHeaders"],
);

// The best context available for a URL, most faithful first.
function contextFor(url, fallbackUrl, referrer) {
  const hit = captured.get(url) ?? (fallbackUrl ? captured.get(fallbackUrl) : undefined);
  if (hit) return hit.headers.map((h) => `${h.name}: ${h.value}`);

  // Nothing captured: a context-menu download of a link nobody ever fetched.
  // Reconstruct what can be reconstructed and let the cookie jar do the rest.
  const headers = [`User-Agent: ${navigator.userAgent}`];
  if (referrer) headers.push(`Referer: ${referrer}`);
  return headers;
}

async function cookiesFor(url) {
  try {
    // Structured cookies, not a Cookie header: the daemon writes a jar and
    // libcurl does per-request domain and path matching, so a redirect to a CDN
    // neither leaks the session cookie nor loses it.
    return await chrome.cookies.getAll({ url });
  } catch (e) {
    console.warn("siphon: cannot read cookies for", url, e);
    return [];
  }
}

// ---------------------------------------------------------------------------
// Sending a download to siphond
// ---------------------------------------------------------------------------
async function sendToSiphon(url, { filename = "", referrer = "", finalUrl = "",
                                   kind = "http" } = {}) {
  const [cookies, settings] = await Promise.all([
    cookiesFor(url),
    chrome.storage.sync.get({ saveDir: "", connections: 0 }),
  ]);

  const request = {
    type: "add",
    url,
    filename,
    headers: contextFor(url, finalUrl, referrer),
    cookies,
    // 0 means "measure it". The right number is a property of the server and
    // the link, not of a settings page.
    connections: settings.connections,
    // Which engine. Sent explicitly rather than left to a default because the
    // daemon cannot tell a video page from a direct link without fetching one,
    // and this extension is the half that knows which the user clicked.
    kind,
  };
  if (settings.saveDir) request.save_dir = settings.saveDir;

  const reply = await send(request);
  if (!reply.ok) throw new Error(reply.error ?? "siphond refused the download");
  return reply.task;
}

function notify(title, message) {
  chrome.notifications.create({
    type: "basic",
    // runtime.getURL, not the bare path. A relative URL here resolves against
    // the *service worker's* location -- background/ -- so "icons/icon128.png"
    // asks for background/icons/icon128.png, which does not exist. Chrome then
    // rejects the whole notification with "Unable to download all specified
    // images", an uncaught rejection that names no file and no notification, so
    // it reads like a broken image rather than a wrong path. The notification
    // simply never appears.
    iconUrl: chrome.runtime.getURL("icons/icon128.png"),
    title,
    message,
  });
}

// ---------------------------------------------------------------------------
// blob: and data: -- the two schemes siphond cannot fetch
//
// A blob URL is a handle into one page's memory. It is not an address: another
// process gets nothing from it, and neither does another tab. A data URL is the
// bytes themselves, but they live in whatever markup holds them. So for these
// two the direction reverses -- whoever can see the bytes reads them and streams
// them to the daemon, which still does everything else a download gets: a name,
// a folder, a row in the same list, the same verbs.
//
// A data: URL is fetchable right here; a blob: URL is not, and has to be read by
// a function injected into the page that owns it.
// ---------------------------------------------------------------------------

// 4 MiB per chunk. Under the daemon's per-chunk ceiling with room for base64's
// third and the JSON envelope, and small enough that a big file does not become
// one enormous string on either side.
const PUSH_CHUNK = 4 * 1024 * 1024;

function bytesToBase64(bytes) {
  // In 32k pieces: String.fromCharCode applied to a megabyte-long array blows
  // the argument limit, and the failure is a RangeError from deep inside what
  // looks like a working line.
  let binary = "";
  for (let i = 0; i < bytes.length; i += 0x8000) {
    binary += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
  }
  return btoa(binary);
}

async function beginPush({ url, size, contentType, filename }) {
  const settings = await chrome.storage.sync.get({ saveDir: "" });
  const request = {
    type: "add",
    url,
    filename: filename || "",
    kind: "push",
    content_type: contentType || "",
    // A claim, not a promise -- what actually arrives is what the file becomes.
    size: typeof size === "number" ? size : -1,
  };
  if (settings.saveDir) request.save_dir = settings.saveDir;

  const reply = await send(request);
  if (!reply.ok) throw new Error(reply.error ?? "siphond refused the download");
  return reply.task;
}

function pushChunk(task, base64, final) {
  // Awaited by every caller, which is the flow control: the page cannot outrun
  // the daemon because it does not send the next chunk until this one lands.
  return send({ type: "push", task, data: base64, final });
}

// data: URLs, which need no page -- the bytes are in the string.
async function pushDataUrl(url, filename) {
  const res = await fetch(url);
  const blob = await res.blob();
  const task = await beginPush({
    url: "data:", size: blob.size, contentType: blob.type, filename,
  });

  for (let offset = 0; offset < blob.size || offset === 0; offset += PUSH_CHUNK) {
    const end = Math.min(offset + PUSH_CHUNK, blob.size);
    const bytes = new Uint8Array(await blob.slice(offset, end).arrayBuffer());
    const reply = await pushChunk(task, bytesToBase64(bytes), end >= blob.size);
    if (!reply.ok) throw new Error(reply.error ?? "siphond stopped accepting bytes");
    if (end >= blob.size) break;
  }
  return task;
}

// Runs *in the page*, injected. It may not close over anything here: it is
// serialised and re-parsed in another world, so everything it needs is an
// argument and everything it does comes back through runtime messaging.
async function readBlobInPage(url, filename, chunkSize) {
  const toBase64 = (bytes) => {
    let binary = "";
    for (let i = 0; i < bytes.length; i += 0x8000) {
      binary += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
    }
    return btoa(binary);
  };

  try {
    const res = await fetch(url);
    if (!res.ok) throw new Error(`the page returned ${res.status} for that link`);
    const blob = await res.blob();

    const begun = await chrome.runtime.sendMessage({
      type: "push-begin", url, size: blob.size, contentType: blob.type, filename,
    });
    if (!begun?.ok) throw new Error(begun?.error || "siphon refused the download");

    for (let offset = 0; offset < blob.size || offset === 0; offset += chunkSize) {
      const end = Math.min(offset + chunkSize, blob.size);
      const bytes = new Uint8Array(await blob.slice(offset, end).arrayBuffer());
      const reply = await chrome.runtime.sendMessage({
        type: "push-chunk", task: begun.task,
        data: toBase64(bytes), final: end >= blob.size,
      });
      if (!reply?.ok) throw new Error(reply?.error || "siphon stopped accepting bytes");
      if (end >= blob.size) break;
    }
    return { ok: true, task: begun.task, size: blob.size };
  } catch (e) {
    return { ok: false, error: e.message };
  }
}

async function pushBlobUrl(tabId, frameId, url, filename) {
  if (typeof tabId !== "number") {
    throw new Error("that link belongs to a page this extension cannot reach");
  }
  const [result] = await chrome.scripting.executeScript({
    // The exact frame, not just the tab: a blob URL created in an iframe is not
    // resolvable from the top document, and injecting into the wrong one fails
    // with a misleading "network error".
    target: { tabId, frameIds: frameId != null ? [frameId] : undefined },
    func: readBlobInPage,
    args: [url, filename || "", PUSH_CHUNK],
  });
  const value = result?.result;
  if (!value?.ok) throw new Error(value?.error || "the page would not hand over the bytes");
  return value.task;
}

function canPush() {
  return daemonHasFeature(FEATURE.PushedBytes);
}

// ---------------------------------------------------------------------------
// Interception
//
// The known-unfixable case: cancelling a browser download and re-requesting
// breaks single-use signed URLs, because the URL is spent the moment Chrome
// asks for it. There is no clever way around that, so there is an explicit
// retreat -- see onTaskStateChanged.
// ---------------------------------------------------------------------------
const INTERCEPT_EXTENSIONS = new Set([
  "zip", "rar", "7z", "tar", "gz", "bz2", "xz", "zst", "tgz",
  "exe", "msi", "dmg", "deb", "rpm", "appimage", "pkg", "apk", "ipa",
  "mp4", "mkv", "avi", "mov", "wmv", "flv", "webm", "m4v",
  "mp3", "flac", "wav", "aac", "ogg", "opus", "m4a",
  "iso", "img", "pdf", "docx", "xlsx", "pptx", "epub",
]);

// url -> what we cancelled, so the retreat below can put it back.
const intercepted = new Map();

function shouldIntercept(item, settings) {
  if (!settings.autoIntercept) return false;
  const url = item.finalUrl || item.url || "";
  // blob: and data: exist only inside the page that made them; siphond cannot
  // re-request either, so intercepting one turns a working download into a
  // broken one.
  if (url.startsWith("blob:") || url.startsWith("data:")) return false;
  if (!url.startsWith("http://") && !url.startsWith("https://")) return false;

  const name = item.filename || "";
  const dot = name.lastIndexOf(".");
  const ext = dot > 0 ? name.slice(dot + 1).toLowerCase() : "";
  const bigEnough = (item.fileSize || 0) >= settings.minSize;
  return (ext && INTERCEPT_EXTENSIONS.has(ext)) || bigEnough;
}

chrome.downloads.onDeterminingFilename.addListener((item, suggest) => {
  chrome.storage.sync.get(
    { autoIntercept: true, minSize: 1024 * 1024 },
    async (settings) => {
      if (!shouldIntercept(item, settings)) {
        suggest();
        return;
      }

      const url = item.finalUrl || item.url;
      try {
        const task = await sendToSiphon(url, {
          filename: item.filename,
          referrer: item.referrer,
          finalUrl: item.url,
        });
        intercepted.set(task, { url, filename: item.filename });

        chrome.downloads.cancel(item.id, () => {
          // Erasing keeps a cancelled row out of the downloads page, where it
          // would look like a failure to the user.
          chrome.downloads.erase({ id: item.id });
        });
        notify("siphon", `Downloading ${item.filename || url}`);
      } catch (e) {
        // Chrome keeps the download if we could not hand it over. Failing
        // closed is the point: a download manager that eats downloads when its
        // daemon is down is worse than one that is not used.
        console.warn("siphon: handing back to Chrome:", e.message);
        suggest();
      }
    },
  );
  return true;   // the callback is async
});

// The retreat. A single-use URL is already spent by the time siphond asks for
// it, and the server says 401 or 403. Rather than losing the download, give it
// back to Chrome, which still holds a usable session for it.
function onTaskStateChanged(task) {
  if (task.state !== "failed") return;
  const original = intercepted.get(task.id);
  if (!original) return;
  intercepted.delete(task.id);

  const error = task.error ?? "";
  const authFailure = error.includes("401") || error.includes("403");
  if (!authFailure) {
    notify("siphon — download failed", `${original.filename || original.url}: ${error}`);
    return;
  }

  console.warn("siphon: single-use URL, letting Chrome do it:", error);
  chrome.downloads.download({ url: original.url }, () => {
    if (chrome.runtime.lastError) {
      notify("siphon — download failed", chrome.runtime.lastError.message);
    } else {
      notify("siphon", "That link only works once — Chrome is downloading it.");
    }
  });
}

// ---------------------------------------------------------------------------
// Badge, context menu, lifecycle
// ---------------------------------------------------------------------------
function updateBadge() {
  const active = [...tasks.values()].filter(
    (t) => t.state === "downloading" || t.state === "probing").length;
  chrome.action.setBadgeText({ text: active > 0 ? String(active) : "" });
  chrome.action.setBadgeBackgroundColor({ color: "#3b82f6" });
}

chrome.runtime.onInstalled.addListener(() => {
  chrome.contextMenus.create({
    id: "siphon-download",
    title: "Download with siphon",
    contexts: ["link", "image", "video", "audio"],
  });
  // A separate item rather than a guess. Right-clicking a link to an .mp4 and
  // right-clicking a link to a video *page* look identical from here, and the
  // two want opposite engines -- so the user's choice of menu item is the
  // answer, and it is available on the page itself because a media page usually
  // has no link worth right-clicking.
  chrome.contextMenus.create({
    id: "siphon-media",
    title: "Download media with siphon (yt-dlp)",
    contexts: ["page", "link", "video", "audio"],
    // Off until the daemon has said it can. onInstalled runs before any
    // handshake, so the honest starting state is "not offered".
    visible: false,
  });
});

chrome.contextMenus.onClicked.addListener((info, tab) => {
  const media = info.menuItemId === "siphon-media";
  if (info.menuItemId !== "siphon-download" && !media) return;

  // For the media item the page itself is the usual target: that is where the
  // video lives, and a link inside it is more often a related video than the
  // one being watched.
  const url = media
    ? (info.linkUrl || info.srcUrl || info.pageUrl || tab?.url)
    : (info.linkUrl || info.srcUrl);
  if (!url) return;

  // Generated inside the page: siphond has no request it could make for these,
  // so the bytes are read where they are and streamed to it instead.
  const generated = url.startsWith("blob:") || url.startsWith("data:");
  if (generated && !media) {
    if (!canPush()) {
      notify("siphon", "That link is generated inside the page, and this "
                       + "siphond is too old to accept it. Update siphond.");
      return;
    }
    const push = url.startsWith("data:")
      ? pushDataUrl(url, "")
      : pushBlobUrl(tab?.id, info.frameId, url, "");
    push
      .then(() => notify("siphon", "Saved from the page."))
      .catch((e) => notify("siphon — not saved", e.message));
    return;
  }
  if (generated && media) {
    // yt-dlp takes a URL it can fetch, and neither of these is one.
    notify("siphon — not queued",
           "yt-dlp cannot read a link generated inside the page.");
    return;
  }

  sendToSiphon(url, {
    referrer: info.pageUrl || tab?.url || "",
    kind: media ? "media" : "http",
  })
    .then(() => notify("siphon", media ? "Handed to yt-dlp." : "Queued."))
    .catch((e) => notify("siphon — not queued", e.message));
});

// Messages from the popup, and from the reader injected into a page.
chrome.runtime.onMessage.addListener((message, _sender, sendResponse) => {
  (async () => {
    try {
      switch (message.type) {
        // From readBlobInPage. It cannot talk to siphond itself -- a content
        // script has no native messaging -- so the relay goes through here.
        case "push-begin":
          sendResponse({ ok: true, task: await beginPush(message) });
          return;
        case "push-chunk":
          sendResponse(await pushChunk(message.task, message.data, message.final));
          return;
        case "status":
          if (!daemon) await handshake();
          sendResponse({
            connected: !!daemon,
            daemon,
            headerReplay: daemonHasFeature(FEATURE.HeaderReplay),
            media: daemonHasMedia(),
            // The popup makes a filename clickable on this. Doing that against
            // a daemon that would refuse the verb is offering something that
            // does not work, which is worse than not offering it.
            reveal: canReveal(),
          });
          return;
        case "list":
          sendResponse(await send({ type: "list" }));
          return;
        case "add":
          // A data: URL pasted into the popup is the one generated link that can
          // arrive without a page behind it -- the bytes are in the string, so
          // this worker can read them itself. blob: cannot: it is meaningless
          // outside the document that made it, and there is no document here.
          if (message.url?.startsWith("data:") && message.kind !== "media") {
            if (!canPush()) throw new Error("this siphond cannot accept a data: URL");
            sendResponse({ ok: true, task: await pushDataUrl(message.url, "") });
            return;
          }
          if (message.url?.startsWith("blob:")) {
            throw new Error("a blob: link only exists inside its own page — "
                            + "right-click it there and choose Download with siphon");
          }
          sendResponse({
            ok: true,
            task: await sendToSiphon(message.url, { kind: message.kind ?? "http" }),
          });
          return;
        case "clear":
          sendResponse({ ok: true, cleared: await clearFinished() });
          return;
        case "reveal":
          // The task id, never a path. siphond opens what its own record says
          // it wrote, so nothing here -- and nothing a page could talk this
          // extension into -- chooses which location gets opened.
          //
          // Two separate refusals, because they need two different remedies and
          // the popup shows whichever comes back verbatim. A daemon that is not
          // there is not an old daemon.
          if (!daemon) await handshake();
          if (!daemon) throw new Error("siphond is not running");
          if (!canReveal()) {
            throw new Error("this siphond cannot open a file manager — update siphond");
          }
          sendResponse(await send({ type: "reveal", task: message.task }));
          return;
        case "pause":
        case "resume":
        case "cancel":
        case "remove":
          sendResponse(await send({ type: message.type, task: message.task }));
          return;
        default:
          sendResponse({ ok: false, error: `unknown message: ${message.type}` });
      }
    } catch (e) {
      sendResponse({ ok: false, error: e.message });
    }
  })();
  return true;   // keep the channel open for the async reply
});

// Connect on startup rather than waiting for the first download: the handshake
// is what tells the popup whether siphond is even there.
connect();
