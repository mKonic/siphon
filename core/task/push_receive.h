#pragma once
// A task whose bytes arrive from the client instead of from the network.
//
// `blob:` and `data:` URLs are not addresses. A blob URL is a handle into one
// page's memory and is meaningless anywhere else -- another process, or even
// another tab, gets nothing from it. A data URL *is* the bytes, but they live in
// whatever page holds the markup. Either way there is no request this daemon
// could make to fetch one, however faithfully it replays the browser's headers
// and cookies, which is the assumption every other transfer here is built on.
//
// So this one runs backwards. The extension reads the bytes where they exist and
// streams them in over the control connection; the daemon does the rest of what
// a task is -- picking a name, filing it by kind, preallocating, reporting into
// the same list with the same verbs. The alternative was letting the browser save
// those two schemes itself, which means a download manager that quietly is not
// managing some of the downloads.
//
// Threads: run() blocks on its task's own thread, exactly like the other two.
// push() and finish() are called from a session thread and hand over through the
// queue below, so the file is still only ever written by one thread.

#include "core/store/output_file.h"
#include "core/task/download.h"
#include "core/task/transfer.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace siphon::task {

class PushReceive : public Transfer {
public:
    explicit PushReceive(DownloadSpec spec);
    ~PushReceive() override;

    // Decides the output path and opens the file. There is nothing to probe --
    // the client already knows the size, or nobody does.
    std::expected<void, std::string> prepare() override;

    // Blocks writing chunks as they arrive, until finish(), cancel, or the
    // client goes away.
    Outcome run(std::string& error) override;

    // Nothing to limit: the bytes are already on this machine and the cost of
    // moving them is a memcpy. Throttling here would only make a paste slower.
    void set_max_rate(int64_t) override {}

    void request_pause() override;
    void request_cancel() override;

    Progress progress() const override;

    // No control file. A push cannot be resumed after a restart: the page that
    // held the bytes is gone, and a half-written file with a sidecar promising
    // the rest would be a promise nothing can keep.
    void save_state() override {}

    const std::filesystem::path& output_path() const override { return m_output_path; }

    // --- called from a session thread ---------------------------------------

    // Hand over one chunk. False when the task is no longer accepting bytes,
    // with why in `error` -- a client that keeps pushing into a cancelled task
    // should be told rather than have its bytes dropped.
    bool push(std::vector<uint8_t> bytes, std::string& error);
    // No more are coming. The size at this point is the size, whatever was
    // declared at add time.
    void finish();
    // The client gave up, or its connection dropped mid-stream. Distinct from
    // cancel: cancel is a user throwing the file away, this is a transfer that
    // broke, and only one of them keeps the partial file.
    void abandon(std::string reason);

private:
    // How long run() waits with nothing arriving before it decides the client
    // is not coming back. Long enough to cover a page reading a large blob into
    // memory before the first chunk, short enough that a task cannot sit in
    // "downloading" forever because a tab was closed.
    static constexpr int kIdleTimeoutSeconds = 120;

    DownloadSpec m_spec;
    store::OutputFile m_file;
    std::filesystem::path m_output_path;

    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::deque<std::vector<uint8_t>> m_queue;
    bool m_final = false;
    std::string m_abandoned;

    std::atomic<bool> m_cancel{false};
    std::atomic<bool> m_pause{false};
    std::atomic<int64_t> m_written{0};
    std::atomic<int64_t> m_total{-1};
    std::atomic<double> m_rate{0};
    std::atomic<bool> m_accepting{true};
};

// A name for something that never had one. `data:` URLs carry no filename at
// all and blob URLs carry a UUID, so the content type is usually the only clue
// there is; `download` plus a guessed extension beats a 36-character hex name.
// Returns an empty extension when the type is unknown rather than inventing one.
std::string extension_for_content_type(std::string_view content_type);

}  // namespace siphon::task
