// ATV2 SPIKE-ONLY stub for the D3D11 GPU GS backend on Switch.
//
// gs_gpu_backend.cpp is Windows/D3D11-only and is excluded from the Switch
// build (see ps2xRuntime/CMakeLists.txt, PS2X_IS_SWITCH). gs_frontend.cpp
// still references the backend-selection entry points; these stubs make the
// GPU backend permanently unavailable so the frontend always falls back to
// the CPU GS, exactly as it does on desktop when gsCreateGpuBackend fails.
#include "../src/lib/gs/gs_gpu_backend.h"

std::unique_ptr<GSRasterBackend> gsCreateGpuBackend(uint32_t)
{
    return nullptr;
}

bool gsIsGpuBackend(const GSRasterBackend *)
{
    return false;
}

void gsGpuRestoreClutState(GSRasterBackend *, const std::array<uint16_t, 512> &, const std::array<uint32_t, 2> &)
{
}

// Declared as an extern forward declaration inside gs_frontend.cpp.
void gsGpuSubmitMany(GSRasterBackend *, const GSPrimitiveBatch *const *, size_t)
{
}
