#pragma once

// Where a slow Present waits: while OpenFG runs, a present that takes over 60 ms gets the call stacks of its thread
// (at 60 and 150 ms) and of every thread in the swapchain / Streamline / driver modules logged, as module + offset
// (nearest export). Few reports per session.

namespace OpenFG::StallWatch
{

void Begin(); // right before the swapchain's own Present
void End();
// The other threads, taken and logged by the watch thread (something waited too long elsewhere: `why`); returns at
// once. Few per session.
void Snapshot(const char* why);

} // namespace OpenFG::StallWatch
