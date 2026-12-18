#include "uac2.h"
#include <string.h>

enum { ENT_CLOCK = 1, ENT_SELECTOR, ENT_MULTIPLIER, ENT_TERMINAL };

typedef struct { uint8_t id, kind, next; } Entity;

typedef struct {
    Uac2Alt a;
    uint8_t iface;
    uint8_t term_link;
} AltTmp;

int uac2_parse_config(const uint8_t *cfg, size_t len, Uac2Info *out) {
    Entity ents[32];
    int nents = 0;
    AltTmp tmp[16];
    int ntmp = 0;
    int cur = -1;            // index into tmp for the current AS alt, -1 if not inside one
    int in_ac = 0;
    uint8_t first_clock = 0;

    memset(out, 0, sizeof(*out));

    for (size_t i = 0; i + 2 <= len;) {
        uint8_t bl = cfg[i], type = cfg[i + 1];
        if (bl < 2 || i + bl > len) break;
        const uint8_t *d = cfg + i;

        if (type == 0x04 && bl >= 9) {               // INTERFACE
            uint8_t cls = d[5], sub = d[6], proto = d[7];
            in_ac = (cls == 1 && sub == 1);
            cur = -1;
            if (in_ac) out->ac_iface = d[2];
            if (cls == 1 && sub == 2 && proto == 0x20 && d[3] != 0 && ntmp < 16) {
                cur = ntmp++;
                memset(&tmp[cur], 0, sizeof(tmp[cur]));
                tmp[cur].iface = d[2];
                tmp[cur].a.alt = d[3];
            }
        } else if (type == 0x24 && bl >= 3) {        // CS_INTERFACE
            uint8_t st = d[2];
            if (in_ac && nents < 32) {
                if (st == 0x0A && bl >= 8) {          // CLOCK_SOURCE
                    ents[nents++] = (Entity){ d[3], ENT_CLOCK, 0 };
                    if (!first_clock) first_clock = d[3];
                } else if (st == 0x0B && bl >= 6) {   // CLOCK_SELECTOR: first input pin
                    ents[nents++] = (Entity){ d[3], ENT_SELECTOR, d[5] };
                } else if (st == 0x0C && bl >= 7) {   // CLOCK_MULTIPLIER
                    ents[nents++] = (Entity){ d[3], ENT_MULTIPLIER, d[4] };
                } else if (st == 0x02 && bl >= 17) {  // INPUT_TERMINAL: bCSourceID
                    ents[nents++] = (Entity){ d[3], ENT_TERMINAL, d[7] };
                }
            } else if (cur >= 0) {
                if (st == 0x01 && bl >= 16) {         // AS_GENERAL
                    tmp[cur].term_link = d[3];
                    tmp[cur].a.channels = d[10];
                } else if (st == 0x02 && bl >= 6) {   // FORMAT_TYPE (Type I)
                    tmp[cur].a.subslot = d[4];
                    tmp[cur].a.bits = d[5];
                }
            }
        } else if (type == 0x05 && bl >= 7 && cur >= 0) { // ENDPOINT
            uint8_t addr = d[2], attr = d[3];
            if ((attr & 3) == 1) {                    // isochronous
                if (!(addr & 0x80)) {
                    tmp[cur].a.ep_out = addr;
                    tmp[cur].a.ep_attr = attr;
                    tmp[cur].a.ep_maxpkt = (uint16_t)(d[4] | (d[5] << 8));
                    tmp[cur].a.ep_interval = d[6];
                } else if (((attr >> 4) & 3) == 1) {  // explicit feedback
                    tmp[cur].a.ep_fb = addr;
                }
            }
        }
        i += bl;
    }

    // First AS interface that has an iso OUT data endpoint is the playback stream.
    int found = -1;
    for (int k = 0; k < ntmp; k++)
        if (tmp[k].a.ep_out) { found = tmp[k].iface; break; }
    if (found < 0) return -1;
    out->as_iface = (uint8_t)found;

    uint8_t link = 0;
    for (int k = 0; k < ntmp && out->alt_count < UAC2_MAX_ALTS; k++) {
        if (tmp[k].iface != found || !tmp[k].a.ep_out) continue;
        out->alts[out->alt_count++] = tmp[k].a;
        if (!link) link = tmp[k].term_link;
    }

    // Follow terminal -> selector/multiplier -> clock source.
    uint8_t id = link;
    for (int hop = 0; hop < 8 && id; hop++) {
        int e = -1;
        for (int k = 0; k < nents; k++) if (ents[k].id == id) { e = k; break; }
        if (e < 0) break;
        if (ents[e].kind == ENT_CLOCK) { out->clock_id = id; break; }
        id = ents[e].next;
    }
    if (!out->clock_id) out->clock_id = first_clock;
    return 0;
}

const Uac2Alt *uac2_pick_alt(const Uac2Info *info) {
    for (int k = 0; k < info->alt_count; k++)
        if (info->alts[k].subslot == 2 && info->alts[k].channels == 2) return &info->alts[k];
    for (int k = 0; k < info->alt_count; k++)
        if (info->alts[k].subslot >= 2 && info->alts[k].subslot <= 4 && info->alts[k].channels) return &info->alts[k];
    return NULL;
}

size_t uac1_build_config(const uint8_t *real_cfg, const Uac2Info *info, const Uac2Alt *alt, int with_fu, uint8_t *out, size_t cap) {
    uint8_t b[160];
    size_t n = 0;
#define PUT(...) do { const uint8_t d_[] = { __VA_ARGS__ }; memcpy(b + n, d_, sizeof(d_)); n += sizeof(d_); } while (0)
    const uint8_t ac = info->ac_iface, as = info->as_iface;
    const uint8_t ac_len = (uint8_t)(9 + 12 + (with_fu ? 10 : 0) + 9);
    const uint8_t ot_src = with_fu ? 2 : 1;
    const uint32_t rate = 48000;

    // CONFIGURATION: value, attributes and power copied from the real one; wTotalLength patched below.
    PUT(9, 0x02, 0, 0, 2, real_cfg[5], 0, real_cfg[7], real_cfg[8]);
    // AudioControl interface + UAC1 header (one streaming interface).
    PUT(9, 0x04, ac, 0, 0, 0x01, 0x01, 0x00, 0);
    PUT(9, 0x24, 0x01, 0x00, 0x01, ac_len, 0, 1, as);
    // INPUT_TERMINAL 1: USB streaming, stereo L/R.
    PUT(12, 0x24, 0x02, 1, 0x01, 0x01, 0, alt->channels, alt->channels == 2 ? 0x03 : 0x00, 0x00, 0, 0);
    // FEATURE_UNIT 2: master mute + volume.
    if (with_fu) PUT(10, 0x24, 0x06, 2, 1, 1, 0x03, 0, 0, 0);
    // OUTPUT_TERMINAL 3: headphones.
    PUT(9, 0x24, 0x03, 3, 0x02, 0x03, 0, ot_src, 0);
    // AudioStreaming interface: alt 0 (no endpoints) and the real playback alt.
    PUT(9, 0x04, as, 0, 0, 0x01, 0x02, 0x00, 0);
    PUT(9, 0x04, as, alt->alt, 1, 0x01, 0x02, 0x00, 0);
    // AS_GENERAL: linked to terminal 1, PCM.
    PUT(7, 0x24, 0x01, 1, 1, 0x01, 0x00);
    // FORMAT_TYPE I, one discrete rate.
    PUT(11, 0x24, 0x02, 0x01, alt->channels, alt->subslot, alt->bits, 1,
        (uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16));
    // Iso OUT endpoint, real address/size/interval, declared adaptive (no feedback endpoint).
    PUT(9, 0x05, alt->ep_out, 0x09, (uint8_t)alt->ep_maxpkt, (uint8_t)(alt->ep_maxpkt >> 8), alt->ep_interval, 0, 0);
    // CS endpoint general: no sampling-frequency control, so the host does not send UAC1 rate requests.
    PUT(7, 0x25, 0x01, 0x00, 0, 0, 0);
#undef PUT
    b[2] = (uint8_t)n;
    b[3] = (uint8_t)(n >> 8);
    if (n > cap) return 0;
    memcpy(out, b, n);
    return n;
}
