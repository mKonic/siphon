// The popup. Talks only to the service worker, never to the native host
// directly -- one port, one place that knows the protocol.

const $ = (id) => document.getElementById(id);

function ask(message) {
  return new Promise((resolve) => {
    chrome.runtime.sendMessage(message, (reply) => {
      if (chrome.runtime.lastError) {
        resolve({ ok: false, error: chrome.runtime.lastError.message });
      } else {
        resolve(reply ?? { ok: false, error: "no reply from the extension" });
      }
    });
  });
}

// What the daemon means by finished, mirrored here for one decision only:
// whether there is anything for Clear all to do. The daemon decides what it
// actually clears -- this list being a tick out of date can at worst offer a
// button that turns out to have nothing to remove.
const FINISHED = new Set(["completed", "failed", "cancelled"]);

// What this daemon can do, refreshed from every status reply. Only the popup's
// affordances depend on it: a filename is clickable when siphond can open a
// file manager, and not otherwise.
const can = { reveal: false };

// A line under the header for things that are worth saying once and not worth
// keeping: what Clear all removed, or why a click on a filename did nothing. A
// download's own failure is not one of these -- that belongs in its row, where
// it stays as long as the failure does.
let noticeTimer = 0;

function notice(text, bad = false) {
  const node = $("notice");
  node.textContent = text;
  node.classList.toggle("notice--bad", bad);
  node.hidden = false;
  clearTimeout(noticeTimer);
  noticeTimer = setTimeout(() => { node.hidden = true; }, 6000);
}

function humanBytes(n) {
  if (n === undefined || n === null || n < 0) return "?";
  const units = ["B", "KiB", "MiB", "GiB", "TiB"];
  let v = n;
  let u = 0;
  while (v >= 1024 && u < units.length - 1) { v /= 1024; u += 1; }
  return `${u === 0 ? v : v.toFixed(1)} ${units[u]}`;
}

function humanRate(bytesPerSec) {
  return bytesPerSec > 0 ? `${humanBytes(bytesPerSec)}/s` : "";
}

// Seconds left at the current rate. Deliberately absent rather than guessed
// when the rate is zero -- a stuck "1 second remaining" is worse than nothing.
function humanEta(task) {
  if (!task.rate || task.rate <= 0 || !task.total || task.total < 0) return "";
  const left = task.total - task.downloaded;
  if (left <= 0) return "";
  const secs = Math.round(left / task.rate);
  if (secs < 60) return `${secs}s left`;
  if (secs < 3600) return `${Math.round(secs / 60)}m left`;
  return `${(secs / 3600).toFixed(1)}h left`;
}

// A download that lost a connection and is waiting out its backoff has no rate
// and no connections -- exactly what a hung one looks like. Saying so is the
// difference between "it is working on it" and "it is broken", which is the
// only question anyone opens this popup to answer.
//
// Only while it is happening. A count of drops already recovered from is the
// engine talking about itself: nothing follows from it, and it sat in the one
// line that should say what the download is doing right now.
function reconnectingNote(task) {
  if (!task.retries) return "";
  return task.state === "downloading" && !(task.rate > 0) ? "reconnecting…" : "";
}

function actionsFor(task) {
  switch (task.state) {
    case "downloading":
    case "probing":
      return [["pause", "Pause"], ["cancel", "Cancel"]];
    case "queued":
      return [["cancel", "Cancel"]];
    case "paused":
      return [["resume", "Resume"], ["cancel", "Cancel"]];
    default:
      return [["remove", "Clear"]];
  }
}

// --- rendering -------------------------------------------------------------
//
// The list is *patched*, never rebuilt. An earlier version cleared the <ul> and
// recreated every node on each refresh, which is why the popup flickered once a
// second: the clear happened before the `await` for the task list, so for the
// length of a round trip to the daemon the popup was showing an empty list, and
// then refilled. Rebuilding also threw away focus, hover and text selection
// every tick.
//
// So each task keeps its nodes for as long as it is in the list, and a refresh
// writes only the strings that actually changed.

const rows = new Map();   // task id -> the nodes rendering it

function setText(node, text) {
  if (node.textContent !== text) node.textContent = text;
}

function createRow(task) {
  const li = document.createElement("li");
  li.className = "task";

  const top = document.createElement("div");
  top.className = "task__top";

  const name = document.createElement("span");
  name.className = "task__name";
  // Bound once, when the row is made. The row outlives every refresh and the
  // handler reads `row`, so it always acts on the task as it is now rather than
  // on the snapshot that happened to be current when the node was created.
  name.addEventListener("click", () => {
    if (!row.revealable) return;
    reveal(row.id);
  });

  const state = document.createElement("span");
  state.className = "task__state";

  top.append(name, state);

  const bar = document.createElement("div");
  bar.className = "bar";
  const fill = document.createElement("div");
  fill.className = "bar__fill";
  bar.append(fill);

  const meta = document.createElement("div");
  meta.className = "task__meta";
  const left = document.createElement("span");
  const middle = document.createElement("span");
  const actions = document.createElement("span");
  actions.className = "task__actions";
  meta.append(left, middle, actions);

  const error = document.createElement("div");
  error.className = "task__error";
  error.hidden = true;

  li.append(top, bar, meta, error);

  const row = { li, name, state, fill, left, middle, actions, error, verbs: "",
                id: task.id, revealable: false };
  rows.set(task.id, row);
  return row;
}

async function reveal(id) {
  const reply = await ask({ type: "reveal", task: id });
  // Nothing is said on success: the file manager appearing is the feedback, and
  // a popup that announces "opened" while the window is still starting is
  // claiming something it does not know.
  if (!reply.ok) notice(reply.error ?? "could not show that file", true);
}

function updateRow(row, task) {
  setText(row.name, task.filename || task.url || "(pending)");

  // A file to show, and a daemon that can show it. Both halves are checked
  // every tick because both change: a running download has no path until it has
  // resolved a name, and the daemon can be restarted underneath the popup.
  row.revealable = can.reveal && !!task.path;
  row.name.classList.toggle("task__name--reveal", row.revealable);
  const title = row.revealable
    ? `Show in the file manager — ${task.path}`
    : (task.path || task.url || "");
  if (row.name.title !== title) row.name.title = title;

  setText(row.state, task.state);

  row.fill.classList.toggle("bar__fill--done", task.state === "completed");
  row.fill.classList.toggle("bar__fill--bad",
    task.state === "failed" || task.state === "cancelled");
  const pct = task.total > 0
    ? Math.min(100, (100 * task.downloaded) / task.total)
    : (task.state === "completed" ? 100 : 0);
  // Two decimals: without rounding, a new width string every frame means a
  // layout on every tick for a bar that has not visibly moved.
  const width = `${pct.toFixed(2)}%`;
  if (row.fill.style.width !== width) row.fill.style.width = width;

  setText(row.left, task.total > 0
    ? `${humanBytes(task.downloaded)} / ${humanBytes(task.total)}`
    : humanBytes(task.downloaded));
  setText(row.middle,
    [humanRate(task.rate), humanEta(task), reconnectingNote(task)]
      .filter(Boolean).join("  ·  "));

  // The buttons depend only on the state, so they are rebuilt only when the set
  // of verbs changes -- not once a second underneath the pointer, which is how
  // a click lands on a button that has just been replaced.
  const wanted = actionsFor(task);
  const key = wanted.map(([verb]) => verb).join(",");
  if (row.verbs !== key) {
    row.actions.textContent = "";
    for (const [verb, label] of wanted) {
      const button = document.createElement("button");
      button.textContent = label;
      button.addEventListener("click", async () => {
        button.disabled = true;
        await ask({ type: verb, task: task.id });
        refresh();
      });
      row.actions.append(button);
    }
    row.verbs = key;
  }

  setText(row.error, task.error ?? "");
  row.error.hidden = !task.error;
}

// Bring the <ul> into line with `tasks`, in order, moving as few nodes as
// possible. Nodes for tasks that are gone are dropped along with their entry.
function reconcile(list, tasks) {
  const live = new Set(tasks.map((t) => t.id));
  for (const [id, row] of rows) {
    if (live.has(id)) continue;
    row.li.remove();
    rows.delete(id);
  }

  let previous = null;
  for (const task of tasks) {
    const row = rows.get(task.id) ?? createRow(task);
    updateRow(row, task);
    // Already in the right place: touching the DOM here would move a node for
    // no reason, and moving a node is what loses a text selection inside it.
    const shouldFollow = previous ? previous.nextSibling : list.firstChild;
    if (shouldFollow !== row.li) list.insertBefore(row.li, shouldFollow);
    previous = row.li;
  }
}

// Guards against two refreshes overlapping. Each one makes two round trips
// through the service worker to the daemon, and on a slow answer the 1s timer
// would start another before the first had drawn -- two reconcile passes
// interleaving over the same nodes.
let refreshing = false;
// ...but a refresh asked for while one is running is remembered rather than
// dropped. The one that matters is the one right after a button press, and
// discarding it left the header saying "3 finished" next to a list that no
// longer had any, until the timer came round again.
let refreshAgain = false;

async function refresh() {
  if (refreshing) {
    refreshAgain = true;
    return;
  }
  refreshing = true;
  try {
    const status = await ask({ type: "status" });
    const badge = $("status");

    if (status.connected) {
      setText(badge, "connected");
      badge.className = "status status--ok";
      $("offline").hidden = true;
      const d = status.daemon ?? {};
      // The daemon says what it can do; the popup does not assume.
      setText($("versions"),
        `siphond ${d.name ?? "?"} (build ${d.build ?? 0}) · protocol ${d.protocol ?? "?"}` +
        (status.headerReplay ? "" : " · no header replay"));
      $("media-row").hidden = !status.media;
      if (!status.media) $("media").checked = false;
      can.reveal = !!status.reveal;
    } else {
      setText(badge, "not running");
      badge.className = "status status--bad";
      $("offline").hidden = false;
      if (status.error) setText($("offline-reason"), status.error);
      setText($("versions"), "");
      $("media-row").hidden = true;
      can.reveal = false;
    }

    // Fetched *before* anything is removed from the list. Clearing first and
    // awaiting afterwards is what made this flicker: the popup spent every
    // round trip showing nothing.
    const reply = await ask({ type: "list" });
    const tasks = reply?.tasks ?? [];
    // Newest first: the thing just added is the thing being looked for.
    tasks.sort((a, b) => b.id - a.id);
    reconcile($("tasks"), tasks);
    $("empty").hidden = tasks.length > 0 || !status.connected;

    // Counted from the list that was just drawn, so the number and the rows
    // agree. Hidden outright when there is nothing to clear rather than
    // disabled: a permanently greyed button is furniture.
    const finished = tasks.filter((t) => FINISHED.has(t.state)).length;
    setText($("finished-count"),
      finished === 1 ? "1 finished" : `${finished} finished`);
    $("list-head").hidden = finished === 0;
  } finally {
    refreshing = false;
    if (refreshAgain) {
      refreshAgain = false;
      refresh();
    }
  }
}

$("add-button").addEventListener("click", async () => {
  const input = $("url");
  const url = input.value.trim();
  if (!url) return;

  $("add-button").disabled = true;
  const reply = await ask({
    type: "add", url, kind: $("media").checked ? "media" : "http",
  });
  $("add-button").disabled = false;

  if (reply.ok) {
    input.value = "";
    $("media").checked = false;
  } else {
    $("offline-reason").textContent = reply.error ?? "could not add that URL";
    $("offline").hidden = false;
  }
  refresh();
});

$("clear-all").addEventListener("click", async () => {
  const button = $("clear-all");
  button.disabled = true;
  const reply = await ask({ type: "clear" });
  button.disabled = false;

  if (!reply.ok) {
    notice(reply.error ?? "could not clear the list", true);
  } else if (reply.cleared === 0) {
    // Possible: a task can finish, or be removed from another client, between
    // the count being drawn and the button being pressed.
    notice("nothing finished to clear");
  } else {
    notice(reply.cleared === 1
      ? "Cleared 1 finished download. The file itself is untouched."
      : `Cleared ${reply.cleared} finished downloads. The files themselves are untouched.`);
  }
  refresh();
});

$("url").addEventListener("keydown", (e) => {
  if (e.key === "Enter") $("add-button").click();
});

refresh();
// While the popup is open, keep it live. It closes on its own, so there is
// nothing to tear down.
setInterval(refresh, 1000);
