#include "iPad.h"
#include "xPad.h"
#include "xTRC.h"
#include "zGame.h"
#include "zGameExtras.h"
#include "zGameState.h"
#include "zScene.h"
#include "zTalkBox.h"
#include "zGlobals.h"
#include "zEntPlayer.h"
#include "psp_stick_curve.h"

extern "C" {
#include "platform.h"
int psp_quick_menu_process_pad(uint32_t buttons, float stick_x, float stick_y, uint32_t* out_buttons);
int psp_quick_menu_rocket_btn(void);
int psp_quick_menu_stick_soft(void);
}

#include <pspctrl.h>
#include <string.h>

static bool s_psp_exit_requested = false;
static U32 s_ui_held_face_mask = 0;
static U32 s_prev_face_mask = 0;

extern "C" bool psp_port_exit_requested(void)
{
    return s_psp_exit_requested || !platform_running();
}

S32 iPadInit()
{
    s_psp_exit_requested = false;
    s_ui_held_face_mask = 0;
    s_prev_face_mask = 0;
    gTrcPad[0].id = 0;
    gTrcPad[0].state = TRC_PadInserted;
    platform_log("iPadInit: PSP controller ready");
    return 1;
}

_tagxPad* iPadEnable(_tagxPad* pad, S16 port)
{
    if (!pad) return NULL;
    pad->port = port;
    pad->slot = 0;
    pad->context.port = port;
    pad->state = (port == 0) ? ePad_Enabled : ePad_Disabled;
    pad->flags = (port == 0) ? 0x3 : 0;
    if (port == 0)
    {
        gTrcPad[0].id = 0;
        gTrcPad[0].state = TRC_PadInserted;
    }
    return pad;
}

S32 iPadConvStick(float value)
{
    if (value > 127.0f) value = 127.0f;
    if (value < -128.0f) value = -128.0f;
    return (S32)value;
}

S32 iPadUpdate(_tagxPad* pad, U32* on)
{
    if (!pad || !on) return 0;
    *on = 0;
    if (pad->port != 0)
    {
        pad->analog1.x = 0;
        pad->analog1.y = 0;
        pad->analog2.x = 0;
        pad->analog2.y = 0;
        return 0;
    }

    BfbbInput input;
    platform_input(&input);
    gTrcPad[0].id = 0;
    gTrcPad[0].state = TRC_PadInserted;

    uint32_t eff_buttons = input.buttons;
    if (psp_quick_menu_process_pad(input.buttons, input.raw_stick_x, input.raw_stick_y, &eff_buttons))
    {
        s_ui_held_face_mask = 0;
        s_prev_face_mask = 0;
        *on = 0;
        pad->analog1.x = 0;
        pad->analog1.y = 0;
        pad->analog2.x = 0;
        pad->analog2.y = 0;
        pad->state = ePad_Enabled;
        return 1;
    }
    input.buttons = eff_buttons;

    U32 bits = 0;
    const bool l_down = (input.buttons & PSP_CTRL_LTRIGGER) != 0;
    const bool r_down = (input.buttons & PSP_CTRL_RTRIGGER) != 0;
    const bool sel_down = (input.buttons & PSP_CTRL_SELECT) != 0;
    const bool d_up = (input.buttons & PSP_CTRL_UP) != 0;
    const bool d_down = (input.buttons & PSP_CTRL_DOWN) != 0;
    const bool d_left = (input.buttons & PSP_CTRL_LEFT) != 0;
    const bool d_right = (input.buttons & PSP_CTRL_RIGHT) != 0;
    const U32 cur_scene_id = globals.sceneCur ? globals.sceneCur->sceneID : 0u;
    const U32 kSceneHB10 = ((U32)'H' << 24) | ((U32)'B' << 16) | ((U32)'1' << 8) | (U32)'0';
    const U32 kScenePG12 = ((U32)'P' << 24) | ((U32)'G' << 16) | ((U32)'1' << 8) | (U32)'2';
    // Monster Gallery kiosk (HB09) and Concept Art Theatre screen (HB10) run inside
    // eGameMode_Game without pause or ztalkbox: treat them as UI menus so D-Pad maps
    // directly (preventing analog2.x horizontal inversion / missing Down) and Triangle exits.
    const bool in_gallery_ui = (zGame_HackIsGallery() != 0) ||
        (cur_scene_id == kSceneHB10 &&
         (globals.player.ControlOff & CONTROL_OWNER_EVENT) != 0);
    // Pinball credits (PG12) keeps normal boulder/camera controls, but _CREDITS MGR UIF
    // exits on eEventPadPressTriangle (no Spin/Bash attacks exist in boulder mode).
    const bool is_credits_scene = (cur_scene_id == kScenePG12);
    const bool in_menu = (gGameMode != eGameMode_Game) || (zGameIsPaused() != 0) || in_gallery_ui;
    // Informational talkboxes (checkpoint/sign prompts) leave gameplay enabled.
    // Trapped conversations and the out-of-bounds tutorial own control. Bungee
    // has its own control owner, so its informational prompt keeps gameplay bits.
    const bool in_ui_or_dialogue = in_menu || is_credits_scene ||
        (ztalkbox::get_active() != NULL &&
         (globals.player.ControlOff & (CONTROL_OWNER_TALK_BOX | CONTROL_OWNER_OOB)) != 0);

    // Full PSP control layout for the entire game:
    //   Analog Stick     -> Move / Steer Cruise Bubble / Menu navigation
    //   X (Cross)        -> Jump / Double Jump / Sandy Glide / Confirm & Advance dialogue
    //   Square           -> Bubble Spin (wand attack) / Patrick Belly / Sandy Karate
    //   Circle           -> Bubble Bounce (air) / Bubble Bowl / Patrick Pick Up / Sandy Lasso
    //   Triangle         -> Bubble Bash (headbutt up) / Bungee Detach / Dialogue Cancel / Menu Back
    //   L                -> Turn camera LEFT (+96); menu tab left (L1 in menus; optional rocket in QuickMenu)
    //   R                -> Turn camera RIGHT (-96) + R1 (Interact / Enter Door / Talk / Signs / menu tab right)
    //   L + R            -> Camera recenter / zoom toggle (XPAD_BUTTON_Z), no yaw spin; Pause cheats (L1|R1)
    //   D-Pad Down (def) -> Cruise Bubble aim / fire / detonate (XPAD_BUTTON_L1; configurable in QuickMenu)
    //   SELECT           -> Gameplay: Show HUD Status (Z + L2/R2) (or Cruise Bubble if selected in QuickMenu)
    //   D-Pad            -> Gameplay: Camera orbit/pitch (except bound Cruise Bubble direction);
    //                       Menu/Pause: Menu navigation (UP/DOWN/LEFT/RIGHT)
    //   START            -> Pause Menu
    //   HOME             -> Exit game (PSP callback)
    // Rocket button mode matches PspRocketButton in psp_quick_menu.h:
    //   0 = D-Pad Down (default), 1 = D-Pad Up, 2 = SELECT, 3 = L (original)
    const int rocket_btn = psp_quick_menu_rocket_btn();
    if (input.buttons & PSP_CTRL_START) bits |= XPAD_BUTTON_START;
    if (sel_down)
    {
        if (!in_menu && rocket_btn == 2)
        {
            bits |= XPAD_BUTTON_L1;
        }
        else
        {
            bits |= XPAD_BUTTON_SELECT;
            if (!in_menu)
            {
                bits |= XPAD_BUTTON_Z | XPAD_BUTTON_L2 | XPAD_BUTTON_R2;
            }
        }
    }
    if (in_menu)
    {
        if (d_up) bits |= XPAD_BUTTON_UP;
        if (d_right) bits |= XPAD_BUTTON_RIGHT;
        if (d_down) bits |= XPAD_BUTTON_DOWN;
        if (d_left) bits |= XPAD_BUTTON_LEFT;
    }
    // In Pause menu, zGameCheats requires strictly (L1 | R1) with no extra bits (like Z).
    // In gameplay, L+R sends only XPAD_BUTTON_Z (camera zoom/recenter) without L1/R1 side effects.
    if (l_down && r_down)
    {
        bits |= in_menu ? (XPAD_BUTTON_L1 | XPAD_BUTTON_R1) : XPAD_BUTTON_Z;
    }
    else
    {
        if (l_down && (in_menu || rocket_btn == 3)) bits |= XPAD_BUTTON_L1;
        if (r_down) bits |= XPAD_BUTTON_R1;
    }
    if (!in_menu)
    {
        if (rocket_btn == 0 && d_down) bits |= XPAD_BUTTON_L1;
        else if (rocket_btn == 1 && d_up) bits |= XPAD_BUTTON_L1;
    }
    if (input.buttons & PSP_CTRL_CROSS) bits |= XPAD_BUTTON_X;
    if (input.buttons & PSP_CTRL_CIRCLE) bits |= XPAD_BUTTON_O;
    // Choose a mapping on physical press and keep it until release, in both
    // directions across UI/gameplay transitions (no phantom Bash or dialogue Quit).
    const U32 face_now = input.buttons & (PSP_CTRL_SQUARE | PSP_CTRL_TRIANGLE);
    s_ui_held_face_mask &= face_now;
    if (in_ui_or_dialogue)
    {
        s_ui_held_face_mask |= face_now & ~s_prev_face_mask;
    }
    s_prev_face_mask = face_now;

    if (input.buttons & PSP_CTRL_SQUARE)
    {
        bits |= (s_ui_held_face_mask & PSP_CTRL_SQUARE)
                    ? XPAD_BUTTON_SQUARE
                    : XPAD_BUTTON_TRIANGLE;
    }
    if (input.buttons & PSP_CTRL_TRIANGLE)
    {
        bits |= (s_ui_held_face_mask & PSP_CTRL_TRIANGLE)
                    ? XPAD_BUTTON_TRIANGLE
                    : XPAD_BUTTON_SQUARE;
    }

    // Single-stick PSP camera synthesis (zCamera reads analog2.x/y with deadzone 32..110):
    // In zCamera.cpp, positive analog2.x (+96) turns camera LEFT and negative (-96) turns RIGHT.
    S8 cam_x = 0;
    S8 cam_y = 0;
    if (!in_menu)
    {
        if (!(l_down && r_down))
        {
            if (l_down || d_left) cam_x = 96;
            else if (r_down || d_right) cam_x = -96;
        }
        const bool cam_up = d_up && (rocket_btn != 1);
        const bool cam_down = d_down && (rocket_btn != 0);
        if (cam_up && !cam_down) cam_y = -96;
        else if (cam_down && !cam_up) cam_y = 96;
    }

    *on = bits;
    float sx = input.raw_stick_x;
    float sy = input.raw_stick_y;
    psp_apply_stick_curve(input.raw_stick_x, input.raw_stick_y,
                          psp_quick_menu_stick_soft() ? PSP_STICK_SOFT : PSP_STICK_LINEAR,
                          in_menu, &sx, &sy);
    pad->analog1.x = (S8)iPadConvStick(sx);
    pad->analog1.y = (S8)iPadConvStick(sy);
    pad->analog2.x = cam_x;
    pad->analog2.y = cam_y;
    pad->state = ePad_Enabled;
    return 1;
}

S32 iPadConvFromGCN(U32 a, U32, U32)
{
    return (S32)a;
}

void iPadRumbleFx(_tagxPad*, _tagxRumble*, F32)
{
}

void iPadStopRumble(_tagxPad*)
{
}

void iPadStopRumble()
{
}

void iPadStartRumble(_tagxPad*, _tagxRumble*)
{
}

void iPadKill()
{
}

extern "C" int psp_talkbox_is_active(void)
{
    return ztalkbox::get_active() != NULL ? 1 : 0;
}
