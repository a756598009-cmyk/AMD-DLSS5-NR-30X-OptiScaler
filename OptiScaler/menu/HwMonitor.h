#pragma once

#include <string>
#include <vector>

// Hardware lines for the FPS overlay. Sensors are read on a thread of their own twice a second; the overlay only
// formats the last reading. The thread stops by itself when no line has been asked for in two seconds.
namespace HwMonitor
{
std::vector<std::string> Lines(bool gpu, bool cpu, bool ram);
}
