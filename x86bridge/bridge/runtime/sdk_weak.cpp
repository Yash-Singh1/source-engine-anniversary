// Globals that inline SDK code in the bridged headers refers to (IModelLoadCallback's
// destructor unregisters itself through `modelinfo`). Weak, so the engine's definitions win
// when the bridge is linked into it; standalone builds get null.
#include "sdk_headers.h"

__attribute__((weak)) IVModelInfo *modelinfo = nullptr;
