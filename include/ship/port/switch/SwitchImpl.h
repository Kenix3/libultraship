#pragma once

#ifdef __SWITCH__
#include <cstdint>

namespace Ship {
class Switch {
  public:
    static void GetDisplaySize(int* width, int* height);
    static bool IsModuleAddress(uintptr_t address);
};
} // namespace Ship
#endif
