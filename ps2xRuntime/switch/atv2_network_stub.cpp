// ATV2 SPIKE-ONLY stub for the network HLE on Switch.
//
// atv2_network_hle.cpp is Winsock-based and is excluded from the Switch build
// (network HLE off for Gate 1; see ps2xRuntime/CMakeLists.txt, PS2X_IS_SWITCH).
// scus_97211_overrides.cpp calls registerAtv2NetworkHle() unconditionally, so
// this no-op keeps that call site satisfied: no network syscalls are
// registered and the game's online paths stay unimplemented on Switch.
#include "ps2_runtime.h"

void registerAtv2NetworkHle(PS2Runtime &)
{
}
