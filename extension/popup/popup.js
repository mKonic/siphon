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
function retryNote(task) {
  if (!task.retries) return "";
  if (task.state === "downloading" && !(task.rate > 0)) return "reconnecting…";
  return `recovered from ${task.retries} drop${task.retries === 1 ? "" : "s"}`;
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

function renderTask(task) {
  const li = document.createElement("li");
  li.className = "task";

  const top = document.createElement("div");
  top.className = "task__top";

  const name = document.createElement("span");
  name.className = "task__name";
  name.textContent = task.filename || task.url || "(pending)";
  name.title = task.path || task.url || "";

  const state = document.createElement("span");
  state.className = "task__state";
  state.textContent = task.state;

  top.append(name, state);

  const bar = document.createElement("div");
  bar.className = "bar";
  const fill = document.createElement("div");
  fill.className = "bar__fill";
  if (task.state === "completed") fill.classList.add("bar__fill--done");
  if (task.state === "failed" || task.state === "cancelled") {
    fill.classList.add("bar__fill--bad");
  }
  const pct = task.total > 0
    ? Math.min(100, (100 * task.downloaded) / task.total)
    : (task.state === "completed" ? 100 : 0);
  fill.style.width = `${pct}%`;
  bar.append(fill);

  const meta = document.createElement("div");
  meta.className = "task__meta";

  const left = document.createElement("span");
  left.textContent = task.total > 0
    ? `${humanBytes(task.downloaded)} / ${humanBytes(task.total)}`
    : humanBytes(task.downloaded);
  const middle = document.createElement("span");
  middle.textContent = [humanRate(task.rate), humanEta(task), retryNote(task)]
    .filter(Boolean).join("  ·  ");

  const actions = document.createElement("span");
  actions.className = "task__actions";
  for (const [verb, label] of actionsFor(task)) {
    const button = document.createElement("button");
    button.textContent = label;
    button.addEventListener("click", async () => {
      button.disabled = true;
      await ask({ type: verb, task: task.id });
      refresh();
    });
    actions.append(button);
  }

  meta.append(left, middle, actions);
  li.append(top, bar, meta);

  if (task.error) {
    const error = document.createElement("div");
    error.className = "task__error";
    error.textContent = task.error;
    li.append(error);
  }
  return li;
}

async function refresh() {
  const status = await ask({ type: "status" });
  const badge = $("status");

  if (status.connected) {
    badge.textContent = "connected";
    badge.className = "status status--ok";
    $("offline").hidden = true;
    const d = status.daemon ?? {};
    $("versions").textContent =
      `siphond ${d.name ?? "?"} (build ${d.build ?? 0}) · protocol ${d.protocol ?? "?"}`;
    // The daemon says what it can do; the popup does not assume.
    if (!status.headerReplay) {
      $("versions").textContent += " · no header replay";
    }
    $("media-row").hidden = !status.media;
    if (!status.media) $("media").checked = false;
  } else {
    badge.textContent = "not running";
    badge.className = "status status--bad";
    $("offline").hidden = false;
    if (status.error) $("offline-reason").textContent = status.error;
    $("versions").textContent = "";
    $("media-row").hidden = true;
  }

  const list = $("tasks");
  list.textContent = "";

  const reply = await ask({ type: "list" });
  const tasks = reply?.tasks ?? [];
  // Newest first: the thing just added is the thing being looked for.
  tasks.sort((a, b) => b.id - a.id);
  for (const task of tasks) list.append(renderTask(task));
  $("empty").hidden = tasks.length > 0 || !status.connected;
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

$("url").addEventListener("keydown", (e) => {
  if (e.key === "Enter") $("add-button").click();
});

refresh();
// While the popup is open, keep it live. It closes on its own, so there is
// nothing to tear down.
setInterval(refresh, 1000);
