// The Windows relay loop.
//
// ---------------------------------------------------------------------------
// STATUS: scaffolding. Written on Linux, never compiled, never run. The Linux
// session owns host/relay.h (the contract); this file is yours.
// ---------------------------------------------------------------------------
//
// Why this cannot be a translation of relay_posix.cpp: there is no call on
// Windows that waits on "stdin has bytes" and "a named pipe has bytes" at the
// same time. WaitForMultipleObjects waits on *handles being signalled*, and a
// handle to a pipe or a console is not signalled by data arriving. The two
// shapes that do work:
//
//   overlapped     open both ends for overlapped I/O, keep one read pending on
//                  each, and wait on the two OVERLAPPED events. Exact, and the
//                  only version that keeps the drain deadline honest -- but
//                  Chrome hands this process an ordinary synchronous stdin, so
//                  it has to be reopened by name (CONIN$ will not do; this is a
//                  pipe) before an overlapped read is even legal.
//
//   thread-per-    one thread blocking on each direction, frames handed across
//   direction      by a queue. Simpler, and the shape most native messaging
//                  hosts on Windows actually use. The cost is that a blocking
//                  ReadFile on stdin cannot be cancelled, so the drain timeout
//                  has to come from the daemon side and the stdin thread has to
//                  be allowed to die with the process.
//
// The second is recommended -- see design/porting-windows.md -- because the
// relay's correctness condition is about *ordering*, not about latency: what
// must hold is that the reply in flight when Chrome closes stdin still reaches
// stdout. A queue with one reader per direction gets that right by
// construction, and tests/relay-test.sh is what proves it either way.

#include "host/relay.h"

#include "core/log.h"
#include "proto/siphon_proto.h"

#include <windows.h>

namespace siphon::host {

int relay(plat::Handle daemon) {
    // TODO(win32): implement. Whichever shape is chosen, these must hold, and
    // each of them is a real bug that has already been paid for once on Linux:
    //
    //   1. stdin EOF stops the read side only; the loop drains the daemon for
    //      kDrainMs afterwards. Getting this wrong loses the reply to every
    //      sendNativeMessage call, which is 100% of them, and it looks like an
    //      extension bug rather than a relay bug.
    //   2. A frame from the daemon larger than kMaxFrameToBrowser is dropped
    //      with a complaint, never written. Writing it desynchronises the
    //      stream and takes down the port for every later message too.
    //   3. Frames from the daemon are drained before stdin is looked at again,
    //      so a pending reply is delivered before an EOF can end the loop.
    //   4. The relay never parses a message body. It is a re-framer; that is
    //      what lets the protocol grow without touching this binary.
    (void)daemon;
    LOG_ERROR("the Windows relay is not implemented yet");
    return 1;
}

}  // namespace siphon::host
