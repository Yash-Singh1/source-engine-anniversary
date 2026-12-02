// Extra layouts for audit.py. Keep these separate from the adapter generator's
// translation unit so they cannot change how it classifies incomplete types.
#include "sdk_headers.h"
#include "enginesprite.h"
#include "mouthinfo.h"
#include "sentence.h"
#include "soundinfo.h"
#include "PlayerState.h"
#include "dlight.h"
#include "overlaytext.h"
#include "tier1/utlstring.h"
#ifndef _WIN32
#include "engine/audio/sound.h"
#include "tier1/utl_i386.h"
#endif

struct X86BAuditCallbacks {
    CreateInterfaceFn CreateInterface;
    CreateClientClassFn CreateClientClass;
    CreateEventFn CreateEvent;
    SendVarProxyFn SendVarProxy;
    SendTableProxyFn SendTableProxy;
    ArrayLengthSendProxyFn ArrayLengthSendProxy;
    RecvVarProxyFn RecvVarProxy;
    DataTableRecvVarProxyFn DataTableRecvVarProxy;
    ArrayLengthRecvProxyFn ArrayLengthRecvProxy;
    FnCommandCallback_t CommandCallback;
    FnChangeCallback_t ChangeCallback;
    FSAsyncCallbackFunc_t AsyncFileReadCallback;
};

// Instantiate the container ABIs even when a method only forward declares them.
struct X86BAuditContainers {
    CUtlMemory<int> memory;
    CUtlVector<int> vector;
    CUtlString string;
#ifndef _WIN32
    CUtlMemory_i386<int> memory_i386;
    CUtlVector_i386<int> vector_i386;
#endif
};
