/*
 * CarPlay Mixable Siri Audio Hook Module
 *
 * Implements the safe probe and opt-in Enhanced Siri (mixable Siri audio,
 * voice trigger disabled) negotiation on top of stock libairplay 210.81.
 *
 * Environment gate: CARPLAY_SIRI_MIXABLE
 *   - unset / "0" / "off" / "false" : probe-only (logs whether the phone
 *     proposes "enhancedSiri" in control SETUP; zero mutation)
 *   - "info"                        : advertises /info enhancedSiriInfo
 *     (enhancedSiriVoice=false, enhancedSiriNotMixable=false,
 *      voiceModelSupportedLanguages=[]) and extendedFeatures+="enhancedSiri"
 *     without adding "enhancedSiri" to SETUP enabledFeatures
 *   - "1" / "on" / "true" / "yes"   : full mixable Siri negotiation
 *     (/info advert + SETUP enabledFeatures+="enhancedSiri" only when
 *      proposed by the phone + HTTP 200 ACK/capture for incoming 'zll ' /
 *      enhancedSiriParameters messages)
 *
 * Copyright (c) 2026 LuKa (@LuKa_dev)
 */

#ifndef CARPLAY_SIRI_MIXABLE_HOOK_H
#define CARPLAY_SIRI_MIXABLE_HOOK_H

#include "../framework/hook_framework.h"

typedef enum {
    SIRI_MIXABLE_MODE_PROBE = 0,
    SIRI_MIXABLE_MODE_INFO_ONLY = 1,
    SIRI_MIXABLE_MODE_NEGOTIATE = 2
} siri_mixable_mode_t;

#define SIRI_ZLL_DUMP_PATH "/tmp/siri_zll_last.bin"
#define SIRI_ZLL_DUMP_MAX_BYTES 65536U

/* iOS 27 AirPlaySender stream types created when "enhancedSiri" is negotiated:
 *   106 (0x6a, 'auxo') = AudioAux (Siri TTS output, VirtualAudioDevice_SiriOutput)
 *   107 (0x6b, 'oovc') = OutOfBandAVVCAudio (Siri mic input)
 * Both require audioType="speechRecognition" and a format in iOS mask 0x28000040
 * (bit 6 = 0x40 = PCM/24000/16/mono, matching MHI2Q QSA voice/mic channels). */
#define SIRI_STREAM_TYPE_AUX 106LL
#define SIRI_STREAM_TYPE_OOVC 107LL
#define SIRI_AUX_AUDIO_TYPE "speechRecognition"
#define SIRI_AUX_FORMAT_PCM_24K_MONO 0x40LL
#define SIRI_AUX_LATENCY_US 80000LL

siri_mixable_mode_t siri_mixable_parse_mode(const char *value);
int siri_mixable_match_zll_request(const char *path, size_t path_len,
                                   const uint8_t *body, size_t body_len);
int siri_mixable_write_zll_dump(const char *path, const uint8_t *body, size_t body_len);
void siri_mixable_set_call_active(int active);
int siri_mixable_is_active(void);

extern const hook_module_def_t siri_mixable_module_def;

#endif /* CARPLAY_SIRI_MIXABLE_HOOK_H */
