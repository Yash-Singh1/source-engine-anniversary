#include "togl/linuxwin/dxabstract.h"
#include <stddef.h>

// Keep these layouts in sync with the records consumed by the arm64 stubs.
static_assert(sizeof(IUnknown) == 12, "PE32 proxy header");
static_assert(offsetof(IUnknown, m_refcount) == 4, "PE32 proxy marker offset");
static_assert(sizeof(D3DPRESENT_PARAMETERS) == 56 && offsetof(D3DPRESENT_PARAMETERS, hDeviceWindow) == 28,
              "PE32 presentation parameters");
static_assert(sizeof(D3DLOCKED_RECT) == 8 && sizeof(D3DLOCKED_BOX) == 12, "PE32 locked records");
static_assert(sizeof(D3DCAPS9) == 156 && offsetof(D3DADAPTER_IDENTIFIER9, VideoMemory) == 1080,
              "PE32 adapter records");

// The PE loader replaces these two exports when the native renderer is active.
void X86BridgeToGLAddRef(IUnknown *object, int which) {
    object->AddRef(which);
}

ULONG X86BridgeToGLRelease(IUnknown *object, int which) {
    return object->Release(which);
}
