#pragma once
// The relay loop, which is the only part of siphon-host the operating system
// has an opinion about.
//
// It has to wait on two things at once -- a frame from Chrome and a frame from
// the daemon -- and neither platform lets that be one blocking read. Linux polls
// two descriptors; Windows cannot poll a named pipe alongside stdin at all and
// needs overlapped reads or a thread per direction. So the loop is the seam,
// and everything around it (arguments, connecting, the one error message the
// extension can always parse) stays in main.cpp where it is written once.

#include "core/platform/platform.h"

namespace siphon::host {

// Move frames between Chrome's stdio port and `daemon` until either side
// closes. Returns the process exit code.
//
// The behaviour both implementations must have, and the reason this is not a
// twenty-line function: **stdin reaching EOF does not end the relay.** Chrome's
// sendNativeMessage writes one frame and closes the pipe immediately, so the
// entire answer is still in flight when EOF is seen. Exiting there loses the
// reply 100% of the time. EOF stops the read side only; the loop then drains
// the daemon until it closes too or goes quiet for kDrainMs. tests/relay-test.sh
// pins this, and it is the single most valuable thing to check after any change
// on either platform.
int relay(plat::Handle daemon);

// How long to keep draining the daemon after Chrome has gone.
inline constexpr int kDrainMs = 2000;

}  // namespace siphon::host
