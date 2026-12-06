//========= Copyright Valve Corporation, All rights reserved. ============//
//
// Purpose: Mixer for ADPCM encoded audio
//
//=============================================================================//

#ifndef SND_WAVE_MIXER_MP3_H
#define SND_WAVE_MIXER_MP3_H
#pragma once

#include "vaudio/ivaudio.h"

class CAudioMixer;
CAudioMixer *CreateMP3Mixer( IWaveData *data, int *pSampleRate );

#endif // SND_WAVE_MIXER_MP3_H
