// Minimal UAC2 config-descriptor parser. No libnx dependency so it can be tested on a PC.
#pragma once
#include <stdint.h>
#include <stddef.h>

#define UAC2_MAX_ALTS 8

typedef struct {
    uint8_t alt;          // bAlternateSetting
    uint8_t channels;     // AS_GENERAL bNrChannels
    uint8_t subslot;      // FORMAT_TYPE bSubslotSize (bytes per sample)
    uint8_t bits;         // FORMAT_TYPE bBitResolution
    uint8_t ep_out;       // iso OUT data endpoint address (0 = none)
    uint8_t ep_attr;      // its bmAttributes
    uint16_t ep_maxpkt;   // its wMaxPacketSize (raw)
    uint8_t ep_interval;  // its bInterval
    uint8_t ep_fb;        // iso IN feedback endpoint address (0 = none)
} Uac2Alt;

typedef struct {
    uint8_t ac_iface;        // AudioControl interface number
    uint8_t as_iface;        // AudioStreaming interface number used for playback
    uint8_t clock_id;        // clock source entity feeding that stream (0 = not found)
    int alt_count;
    Uac2Alt alts[UAC2_MAX_ALTS];
} Uac2Info;

// Returns 0 on success, negative if no UAC2 playback stream was found.
int uac2_parse_config(const uint8_t *cfg, size_t len, Uac2Info *out);

// Picks the alt to use: 16-bit stereo if present, else the first usable alt. Returns NULL if none.
const Uac2Alt *uac2_pick_alt(const Uac2Info *info);

// Builds a UAC1 configuration descriptor describing the same playback stream (one alt: `alt`, at the same
// interface numbers, alt number and endpoint), so a UAC1-only host driver accepts the device.
// with_fu adds a feature unit (id 2) with master mute+volume. Returns the length, or 0 if `cap` is too small.
size_t uac1_build_config(const uint8_t *real_cfg, const Uac2Info *info, const Uac2Alt *alt, int with_fu, uint8_t *out, size_t cap);
