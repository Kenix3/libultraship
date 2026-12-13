#include "ship/port/switch/SwitchImpl.h"

#ifdef __SWITCH__
#include <switch.h>

namespace Ship {
void Switch::GetDisplaySize(int* width, int* height) {
    const bool handheld = appletGetOperationMode() == AppletOperationMode_Handheld;
    *width = handheld ? 1280 : 1920;
    *height = handheld ? 720 : 1080;
}

// libnx does not provide dladdr. Ask Horizon whether a low-address texture
// pointer falls inside the mapped program image before treating it as a pointer.
bool Switch::IsModuleAddress(uintptr_t address) {
    MemoryInfo info{};
    u32 pageInfo = 0;
    if (R_FAILED(svcQueryMemory(&info, &pageInfo, address))) {
        return false;
    }

    switch (info.type & MemState_Type) {
        case MemType_CodeStatic:
        case MemType_CodeMutable:
        case MemType_ModuleCodeStatic:
        case MemType_ModuleCodeMutable:
            return true;
        default:
            return false;
    }
}
} // namespace Ship
#endif
