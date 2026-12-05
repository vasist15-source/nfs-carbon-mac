/* triggers.h - DualSense adaptive triggers (setting adaptive_triggers, Controls, live, default on).
 *
 * While driving with the console layout (gas RT, brake LT, see pad.h) a DualSense gets a spring on both
 * triggers: the brake is heavier than the gas, as a pedal is. While the road or a crash shakes the pad
 * (rumble.h's last motor level) the gas trigger buzzes at a strength that follows it. Anything else (menus,
 * pause, no PS5 pad, setting off) sends "off" once, so a trigger is never left stiff.
 *
 * How: SDL_SendGamepadEffect, the raw DualSense output report (SDL's DS5EffectsState_t: 47 bytes, enable
 * bits1 0x04 = right trigger, 0x08 = left; right trigger block at byte 10, left at 21, 11 bytes each).
 * SDL is exported by the host, so it is looked up with dlsym as pad_family() does; no host change.
 * Trigger modes (Nielk1's DualSense trigger notes): 0x21 feedback = 10 zones, 3-bit strength each,
 * [mode, zone mask lo, hi, strength bits x4]; 0x26 vibration = [mode, zone mask lo, hi, amplitude bits x4,
 * 0, 0, frequency]; 0x05 off.
 * NOT tried on a real DualSense yet (the developer has none). Log lines: "core.nfsc: adaptive triggers ...".
 */
#include <dlfcn.h>

#define TRG_PS5 6 /* SDL_GAMEPAD_TYPE_PS5 */

static void trg_zone_effect(uint8_t *out, unsigned first_zone, unsigned strength) {
    /* 0x21 feedback from first_zone to the end of the travel; strength 1..8 */
    uint32_t force = 0;
    unsigned mask = 0;
    for (unsigned z = first_zone; z < 10; ++z) {
        force |= (uint32_t)((strength - 1) & 7) << (3 * z);
        mask |= 1u << z;
    }
    out[0] = 0x21;
    out[1] = (uint8_t)mask;
    out[2] = (uint8_t)(mask >> 8);
    out[3] = (uint8_t)force;
    out[4] = (uint8_t)(force >> 8);
    out[5] = (uint8_t)(force >> 16);
    out[6] = (uint8_t)(force >> 24);
}

static void trg_buzz_effect(uint8_t *out, unsigned amplitude) {
    /* 0x26 vibration over the whole travel; amplitude 1..8 */
    uint32_t force = 0;
    for (unsigned z = 0; z < 10; ++z)
        force |= (uint32_t)((amplitude - 1) & 7) << (3 * z);
    out[0] = 0x26;
    out[1] = 0xff;
    out[2] = 0x03;
    out[3] = (uint8_t)force;
    out[4] = (uint8_t)(force >> 8);
    out[5] = (uint8_t)(force >> 16);
    out[6] = (uint8_t)(force >> 24);
    out[9] = 40; /* Hz */
}

typedef struct {
    int looked;
    uint32_t *(*get_pads)(int *);
    int (*type_for)(uint32_t);
    void *(*from_id)(uint32_t);
    int (*send)(void *, const void *, int);
    void (*sdl_free)(void *);
} TrgSdl;

static TrgSdl g_trg;
static int g_trg_state = -1;      /* last sent: -1 nothing, 0 off, else 1 + buzz level */
static uint32_t g_trg_pad;        /* SDL instance the last effect went to */
static unsigned g_trg_recheck;

static int trg_send(int state, int buzz) {
    TrgSdl *s = &g_trg;
    if (!s->looked) {
        s->looked = 1;
        s->get_pads = (uint32_t * (*)(int *)) dlsym(RTLD_DEFAULT, "SDL_GetGamepads");
        s->type_for = (int (*)(uint32_t))dlsym(RTLD_DEFAULT, "SDL_GetGamepadTypeForID");
        s->from_id = (void *(*)(uint32_t))dlsym(RTLD_DEFAULT, "SDL_GetGamepadFromID");
        s->send = (int (*)(void *, const void *, int))dlsym(RTLD_DEFAULT, "SDL_SendGamepadEffect");
        s->sdl_free = (void (*)(void *))dlsym(RTLD_DEFAULT, "SDL_free");
    }
    if (!s->get_pads || !s->type_for || !s->from_id || !s->send) return 0;
    int count = 0, sent = 0;
    uint32_t *ids = s->get_pads(&count);
    if (ids && count > 0 && s->type_for(ids[0]) == TRG_PS5) {
        void *pad = s->from_id(ids[0]);
        if (pad) {
            uint8_t fx[47] = {0};
            fx[0] = 0x0c; /* enable right + left trigger effects */
            uint8_t *right = &fx[10], *left = &fx[21];
            if (state) {
                trg_zone_effect(left, 2, 5);    /* brake: firm from a quarter of the travel */
                if (buzz) trg_buzz_effect(right, (unsigned)buzz);
                else trg_zone_effect(right, 3, 2); /* gas: light spring */
            } else {
                right[0] = left[0] = 0x05;
            }
            sent = s->send(pad, fx, (int)sizeof fx) ? 1 : 0;
            g_trg_pad = ids[0];
        }
    }
    if (ids && s->sdl_free) s->sdl_free(ids);
    return sent;
}

static void adaptive_triggers_tick(const PopModApi *api) {
    int on = setting("adaptive_triggers", 1) && setting("console_layout", 1) && get_u32(EX_GAME_STATE) == 6;
    int buzz = 0;
    if (on) {
        unsigned level = g_feedback_sent_level > g_feedback_sent_high ? g_feedback_sent_level : g_feedback_sent_high;
        /* 0 under ~12 %, then 1..4 */
        if (level > 8000) buzz = 1 + (int)((level - 8000u) * 4u / 57536u);
        if (buzz > 4) buzz = 4;
    }
    int want = on ? 1 + buzz : 0;
    /* Look for a new or replaced pad twice a second, so a reconnected DualSense gets its effect again. */
    int recheck = (++g_trg_recheck % 30) == 0;
    if (want == g_trg_state && !recheck) return;
    if (want == 0 && g_trg_state <= 0 && !recheck) return;
    uint32_t before = g_trg_pad;
    int sent = trg_send(want, buzz);
    if (recheck && g_trg_pad == before && want == g_trg_state) return; /* same pad, same effect: nothing to say */
    if (sent && (g_trg_state < 0 || (want == 0) != (g_trg_state == 0))) {
        char line[96];
        snprintf(line, sizeof line, "core.nfsc: adaptive triggers %s", want ? "on" : "off");
        api->log(api, line);
    }
    g_trg_state = want; /* no DualSense: nothing sent, tried again at the next re-check */
}
