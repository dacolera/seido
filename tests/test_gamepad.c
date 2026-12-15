/* Tests of the controller layout: kernel events in, 3DO pad bits out. */
#include "../src/platform/linux/gamepad.h"

#include <linux/input.h>
#include <stdio.h>
#include <string.h>

static int checks, failures;

#define CHECK_PAD(s, want) do { \
        u16 got_ = pad_state_bits(s), want_ = (u16)(want); checks++; \
        if (got_ != want_) { failures++; \
            printf("FAIL %s:%d: pad %04X, expected %04X\n", __FILE__, __LINE__, got_, want_); } \
    } while (0)

/* a controller with a hat, two sticks from 0 to 255 at 128, analog
 * triggers resting at 0 and, when asked, digital ones as well */
static void make(pad_state_t *s, bool digital_triggers)
{
    memset(s, 0, sizeof *s);
    for (int i = 0; i < PAD_ABS; i++) {
        s->has_abs[i] = true;
        s->min[i] = i < 4 ? 0 : -1;
        s->max[i] = i < 4 ? 255 : 1;
        s->rest[i] = s->value[i] = i < 2 ? 128 : 0;
        s->live[i] = true;
    }
    s->has_tl2 = s->has_tr2 = digital_triggers;
}

static void press(pad_state_t *s, int code, int value) { pad_state_event(s, EV_KEY, code, value); }

int main(void)
{
    pad_state_t s;
    make(&s, true);
    CHECK_PAD(&s, 0xFFFF);

    /* the 3DO pad: A B C in a row, L R on the shoulders, P and X */
    static const struct { int code; u16 bit; } buttons[] = {
        { BTN_WEST, PAD_A }, { BTN_SOUTH, PAD_B }, { BTN_EAST, PAD_C },
        { BTN_NORTH, PAD_X }, { BTN_SELECT, PAD_X },
        { BTN_TL, PAD_L }, { BTN_TL2, PAD_L }, { BTN_TR, PAD_R }, { BTN_TR2, PAD_R },
        { BTN_START, PAD_P },
        { BTN_DPAD_UP, PAD_UP }, { BTN_DPAD_DOWN, PAD_DOWN },
        { BTN_DPAD_LEFT, PAD_LEFT }, { BTN_DPAD_RIGHT, PAD_RIGHT },
    };
    for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
        press(&s, buttons[i].code, 1);
        CHECK_PAD(&s, ~buttons[i].bit);
        press(&s, buttons[i].code, 0);
    }
    CHECK_PAD(&s, 0xFFFF);
    press(&s, BTN_MODE, 1);     /* not on the 3DO pad */
    CHECK_PAD(&s, 0xFFFF);
    press(&s, BTN_MODE, 0);

    /* hat */
    pad_state_event(&s, EV_ABS, ABS_HAT0X, -1);
    pad_state_event(&s, EV_ABS, ABS_HAT0Y, 1);
    CHECK_PAD(&s, ~(1 << 14 | 1 << 13));
    pad_state_event(&s, EV_ABS, ABS_HAT0X, 0);
    pad_state_event(&s, EV_ABS, ABS_HAT0Y, 0);

    /* left stick: a little does nothing, half way out is a direction */
    pad_state_event(&s, EV_ABS, ABS_X, 160);
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_X, 250);
    pad_state_event(&s, EV_ABS, ABS_Y, 5);
    CHECK_PAD(&s, ~(1 << 15 | 1 << 12));
    /* the hat wins over the stick */
    pad_state_event(&s, EV_ABS, ABS_HAT0X, -1);
    CHECK_PAD(&s, ~(1 << 14 | 1 << 12));
    pad_state_event(&s, EV_ABS, ABS_HAT0X, 0);
    pad_state_event(&s, EV_ABS, ABS_X, 128);
    pad_state_event(&s, EV_ABS, ABS_Y, 128);

    /* with digital triggers the analog axes are left alone */
    pad_state_event(&s, EV_ABS, ABS_Z, 255);
    CHECK_PAD(&s, 0xFFFF);

    /* without them, the analog triggers count half way down */
    make(&s, false);
    pad_state_event(&s, EV_ABS, ABS_Z, 100);
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_Z, 200);
    pad_state_event(&s, EV_ABS, ABS_RZ, 255);
    CHECK_PAD(&s, ~(1 << 3 | 1 << 7));

    /* a "trigger" that rests in the middle, as some right sticks do, needs
     * to go most of the way */
    make(&s, false);
    s.rest[2] = s.value[2] = 128;
    pad_state_event(&s, EV_ABS, ABS_Z, 180);
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_Z, 240);
    CHECK_PAD(&s, ~(1 << 3));

    /* a wireless receiver whose controller is off reports the sticks at 0
     * and the hat up: nothing counts until they send an event */
    make(&s, true);
    for (int i = 0; i < PAD_ABS; i++)
        s.live[i] = false;
    s.value[0] = s.value[1] = 0;
    s.value[5] = -1;
    CHECK_PAD(&s, 0xFFFF);
    pad_state_event(&s, EV_ABS, ABS_X, 0);
    CHECK_PAD(&s, ~(1 << 14));

    /* drivers that send the left face button as BTN_X (= BTN_NORTH) */
    make(&s, true);
    s.swap_xy = true;
    press(&s, BTN_NORTH, 1);
    CHECK_PAD(&s, ~PAD_A);
    press(&s, BTN_NORTH, 0);
    press(&s, BTN_WEST, 1);
    CHECK_PAD(&s, ~PAD_X);

    /* the analog state (for an analog controller): stick X and Y, R and L triggers */
    u8 a[4];
#define CHECK_ANALOG(x, y, r, l) do { pad_state_analog(&s, a); checks++; \
        if (a[0] != (x) || a[1] != (y) || a[2] != (r) || a[3] != (l)) { failures++; \
            printf("FAIL %s:%d: analog %u %u %u %u\n", __FILE__, __LINE__, a[0], a[1], a[2], a[3]); } \
    } while (0)
    make(&s, false);
    CHECK_ANALOG(128, 128, 0, 0);
    pad_state_event(&s, EV_ABS, ABS_X, 0);
    pad_state_event(&s, EV_ABS, ABS_Y, 255);
    pad_state_event(&s, EV_ABS, ABS_RZ, 255);
    pad_state_event(&s, EV_ABS, ABS_Z, 51);
    CHECK_ANALOG(0, 255, 255, 51);
    /* a stick that never moved stays centred; a digital trigger is all in */
    make(&s, true);
    s.live[0] = false;
    s.value[0] = 0;
    press(&s, BTN_TL2, 1);
    CHECK_ANALOG(128, 128, 0, 255);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
