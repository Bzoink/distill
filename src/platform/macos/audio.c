/* daudio on macOS: miniaudio's device layer, over CoreAudio.

   This translation unit is also where miniaudio's implementation is
   compiled, decoders included, so the audio core links against it. */

#include "miniaudio_config.h"

#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_COREAUDIO
#define MA_ENABLE_NULL

#include "../audio_miniaudio.inc"
