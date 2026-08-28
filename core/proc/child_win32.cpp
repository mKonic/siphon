// The Windows half of core/proc/child.h.
//
// ---------------------------------------------------------------------------
// STATUS: scaffolding. Written on Linux, never compiled, never run. The Linux
// session owns core/proc/child.h (the contract); this file is yours.
// ---------------------------------------------------------------------------
//
// The three properties the header promises, and how each has to be produced
// here. None of them is optional -- every one exists because its absence caused
// a real failure on the Linux side.
//
//   1. **It stops as a group.** yt-dlp spawns ffmpeg, and stopping only yt-dlp
//      leaves ffmpeg holding the output file. Linux uses a process group. The
//      Windows equivalent is a **job object** with
//      JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE: assign the child at creation
//      (CREATE_SUSPENDED, AssignProcessToJobObject, ResumeThread -- in that
//      order, or a fast child can spawn ffmpeg before it is in the job), and
//      TerminateJobObject takes the whole tree down.
//
//   2. **stdout and stderr stay separate.** Merging them means the progress
//      parser has to survive a warning appearing mid-line, and the failure
//      message a user eventually reads has progress spam in it. Two anonymous
//      pipes, and only the write ends marked inheritable -- CreatePipe's
//      SECURITY_ATTRIBUTES applies to both ends, so the read ends have to be
//      un-inherited afterwards with SetHandleInformation or the child holds
//      them open and the parent never sees EOF.
//
//   3. **The child inherits nothing else.** siphond holds its listening
//      endpoint and one handle per connected client; a child that inherited
//      them would keep the endpoint alive after the daemon exited. Linux gets
//      this with close_range after the fork. Windows needs
//      PROC_THREAD_ATTRIBUTE_HANDLE_LIST on an extended STARTUPINFOEX naming
//      exactly the two pipe ends, with bInheritHandles TRUE. Passing TRUE
//      without the handle list inherits *every* inheritable handle in the
//      process, which is the bug this is written to avoid.

#include "core/proc/child.h"

#include "core/log.h"

#include <format>

#include <windows.h>

namespace siphon::proc {

// A process handle and the job it belongs to. Neither is a pid: a pid can be
// reused the moment the process exits, and signalling a reused one is how you
// stop somebody else's program.
struct Child::Native {
    HANDLE process = nullptr;
    HANDLE job = nullptr;
};

bool Child::executable_exists(const std::string& program) {
    if (program.empty()) return false;

    // TODO(win32): must honour PATHEXT, not just PATH. "yt-dlp" on Windows is
    // yt-dlp.exe, and frequently a yt-dlp.cmd shim from pip. Checking only the
    // bare name reports "yt-dlp is not installed" on a machine where it plainly
    // is -- and the daemon uses this answer to decide whether to *offer* media
    // downloads at all, so getting it wrong hides the feature rather than
    // failing it.
    //
    // SearchPathW with a null extension does most of this in one call; PATHEXT
    // still has to be walked for the .cmd case.
    (void)program;
    return false;
}

std::expected<std::unique_ptr<Child>, std::string> Child::spawn(const Command& cmd) {
    // TODO(win32): CreatePipe x2, STARTUPINFOEX with a handle list, a job
    // object, CREATE_SUSPENDED then assign then resume. See the notes above.
    //
    // One more trap with no Linux counterpart: Windows takes a **command line
    // string**, not an argv array, and the child re-splits it. Every argument
    // that contains a space or a quote has to be quoted the way the C runtime
    // parses it back (backslashes before a quote double; a trailing backslash
    // before the closing quote doubles too). yt-dlp is handed a
    // --progress-template containing tabs and percent signs and a URL that may
    // contain anything at all, so naive `join(args, " ")` will corrupt real
    // invocations. Write the quoter, and unit-test it against the argv the
    // Linux side passes -- that test is portable and belongs in the shared
    // suite, not in a Windows-only one.
    (void)cmd;
    return std::unexpected("running subprocesses is not implemented on Windows yet");
}

Child::~Child() {
    plat::close_handle(m_out);
    plat::close_handle(m_err);
    if (m_native) {
        if (m_native->job) ::CloseHandle(m_native->job);       // kills the tree
        if (m_native->process) ::CloseHandle(m_native->process);
    }
}

bool Child::drain(plat::Handle& h, std::string& buffer, Stream stream,
                  const std::function<void(Stream, std::string_view)>& on_line) {
    // TODO(win32): the line-splitting half of this is portable and should be
    // lifted out of both implementations rather than written twice -- it splits
    // on \n *and* \r, because yt-dlp draws its progress bar by returning to the
    // start of the line, and it caps the buffer at 1 MiB so a far end that
    // never emits a newline cannot grow it without bound. Only the read is
    // platform-specific.
    //
    // The read itself cannot be a blocking ReadFile: poll_lines has to come
    // back on a timeout whether or not the child said anything, or pause and
    // cancel stop being responsive. PeekNamedPipe to find out how much is
    // available, then read exactly that, is the usual answer for pipes.
    (void)h; (void)buffer; (void)stream; (void)on_line;
    return false;
}

bool Child::poll_lines(std::chrono::milliseconds timeout,
                       const std::function<void(Stream, std::string_view)>& on_line) {
    (void)timeout; (void)on_line;
    return false;
}

void Child::request_stop() {
    // TODO(win32): there is no clean equivalent of SIGTERM, and pretending
    // otherwise is how the .part file gets corrupted.
    //
    // GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, pid) reaches a child created
    // with CREATE_NEW_PROCESS_GROUP and is the closest thing -- Python installs
    // a handler for it, so yt-dlp does get to unwind. It requires the child to
    // have a console, which conflicts with CREATE_NO_WINDOW, and that conflict
    // is the decision to make: a visible console window for a background
    // download is unacceptable, so the likely answer is a detached console
    // (CREATE_NEW_CONSOLE plus hidden) or accepting TerminateJobObject and
    // discarding the partial fragment instead of resuming into it.
    //
    // Whichever is chosen, write down which, because
    // core/task/media_download.cpp resumes on the assumption that a paused
    // child left a *valid* .part behind.
    LOG_WARN("stopping a subprocess is not implemented on Windows yet");
}

void Child::kill_now() {
    if (m_native && m_native->job) ::TerminateJobObject(m_native->job, 1);
}

int Child::wait() {
    if (m_reaped) return m_status;
    if (!m_native || !m_native->process) return -1;

    ::WaitForSingleObject(m_native->process, INFINITE);
    DWORD code = 0;
    ::GetExitCodeProcess(m_native->process, &code);
    m_reaped = true;
    // The Linux side reports 128+signal for a child that was killed, which is
    // the shell's convention and the one every log reader knows. There is no
    // signal here, so a terminated child reports whatever TerminateJobObject
    // set -- 1 above. Anything that reads this number must not assume the
    // 128+signal encoding; core/task/media_download.cpp's failure_reason() is
    // the one place that does, and it is the place to check.
    m_status = (int)code;
    return m_status;
}

}  // namespace siphon::proc
