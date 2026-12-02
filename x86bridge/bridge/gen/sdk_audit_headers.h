// Extra layouts for audit.py. Keep these separate from the adapter generator's
// translation unit so they cannot change how it classifies incomplete types.
#include "sdk_headers.h"
#include "enginesprite.h"
#include "mouthinfo.h"
#include "sentence.h"
#include "soundinfo.h"
#include "PlayerState.h"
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
};
