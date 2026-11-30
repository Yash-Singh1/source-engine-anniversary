// Playback and capture use SDL. System microphone gain controls are optional.
#include "tier0/platform.h"

#include "voice_mixer_controls.h"

IMixerControls *g_pMixerControls = nullptr;

void InitMixerControls() {}
void ShutdownMixerControls() {}

// Workshop callers in the offline engine accept a null service.
class IWorkshop;
IWorkshop *workshop = nullptr;
