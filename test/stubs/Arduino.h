// Host stand-in for the Arduino core, only what the unit tests need.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

inline unsigned long millis() { return 0; }
