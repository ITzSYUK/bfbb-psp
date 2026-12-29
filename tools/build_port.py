#!/usr/bin/env python3
"""Build system for the native C++ BFBB PSP port (src/port/ + external/bfbb-zcanann).

Never modifies external/bfbb-zcanann. Stages normalized copies of SB/Core/x and
SB/Game into a space-free build directory (required by PSPSDK build.mak), applies
minimal C++98 GCC portability transforms (backslash includes, zMain entry point,
zNPCTypeTiki loop-scope shadow), compiles all 198 engine TUs + src/port/Core/psp
+ src/port/rw with psp-g++, and links bfbb-port.elf -> bfbb-port.prx -> EBOOT.PBP.
"""

from __future__ import annotations

import argparse
import collections
import concurrent.futures
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys

try:
    from .port_shadow_patches import patch_shadows
except ImportError:
    from port_shadow_patches import patch_shadows

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_SOURCE = ROOT / "external" / "bfbb-zcanann"
DEFAULT_STAGE = pathlib.Path("/tmp/bfbb-port-stage")
DEFAULT_BUILD = ROOT / "build" / "psp" / "port"
DEFAULT_PROBE_REPORT = ROOT / "reports" / "cpp-compile-probe.json"
DEFAULT_XMB_DIR = ROOT / "data" / "private" / "xmb"
DEFAULT_XMB_TITLE = "Spongebob Squarepants BFBB"
XMB_SECTION_ORDER = ("ICON0.PNG", "ICON1.PMF", "PIC0.PNG", "PIC1.PNG", "SND0.AT3")
XMB_PNG_EXPECTED_DIMS = {
    "ICON0.PNG": (144, 80),
    "PIC0.PNG": (310, 180),
    "PIC1.PNG": (480, 272),
}

INC_RE = re.compile(r'^(\s*#\s*include\s*[<"])([^">]+)([">])', re.M)


def activate_local_toolchain() -> pathlib.Path:
    env_dir = os.environ.get("PSPDEV")
    candidates: list[pathlib.Path] = []
    if env_dir:
        candidates.append(pathlib.Path(env_dir))
    local = ROOT / "external" / "toolchains" / "v20261001" / "pspdev"
    alias = pathlib.Path("/tmp/bfbb-pspdev-v20261001")
    if sys.platform.startswith("linux") and (local / "bin" / "psp-g++").is_file():
        if alias.is_symlink() and alias.resolve() != local.resolve():
            raise ValueError(f"Временный путь занят другой установкой: {alias}")
        if not alias.exists() and not alias.is_symlink():
            alias.symlink_to(local, target_is_directory=True)
        candidates.insert(0, alias)
    candidates.append(alias)
    if (ROOT / "external" / "toolchains").is_dir():
        for child in sorted((ROOT / "external" / "toolchains").iterdir(), reverse=True):
            candidates.append(child / "pspdev")
            candidates.append(child)
    for cand in candidates:
        if (cand / "bin" / "psp-g++").is_file():
            os.environ["PSPDEV"] = str(cand)
            os.environ["PATH"] = str(cand / "bin") + os.pathsep + os.environ.get("PATH", "")
            return cand
    raise FileNotFoundError("psp-g++ not found. Run under WSL Ubuntu with PSPDEV installed.")


def write_if_changed(path: pathlib.Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    data = text.encode("utf-8")
    if path.is_file() and path.read_bytes() == data:
        return
    path.write_bytes(data)


def copy_file_if_changed(src: pathlib.Path, dst: pathlib.Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    data = src.read_bytes()
    if dst.is_file() and dst.read_bytes() == data:
        return
    dst.write_bytes(data)


def normalize_source_text(rel_posix: str, txt: str) -> str:
    txt = INC_RE.sub(lambda m: m.group(1) + m.group(2).replace("\\", "/") + m.group(3), txt)
    if rel_posix == "include/types.h":
        txt = txt.replace(
            "#if defined(GAMECUBE) || defined(PS2) || defined(XBOX)",
            "#if defined(GAMECUBE) || defined(PS2) || defined(XBOX) || defined(BFBB_PSP_PORT)",
            1,
        )
        txt = re.sub(r"typedef\s+unsigned\s+long\s+size_t\s*;", "#include <stddef.h>", txt)
        txt = re.sub(r"typedef\s+signed\s+long\s+intptr_t\s*;", "#include <stdint.h>", txt)
        txt = re.sub(r"typedef\s+unsigned\s+long\s+uintptr_t\s*;", "#include <stdint.h>", txt)
        txt = txt.replace("#define WEAK __declspec(weak)", "#define WEAK __attribute__((weak))")
    elif rel_posix == "src/SB/Game/zAssetTypes.cpp":
        # SndInfoRead owns an RW copy. The GC handler omits its unload callback,
        # retaining every scene's sound table until iSystemExit on PSP.
        txt = txt.replace(
            "static void Model_Unload(void*, U32);",
            "static void SndInfoUnload(void* data, U32) { RwFree(data); }\n"
            "static void Model_Unload(void*, U32);", 1,
        ) if "static void SndInfoUnload(" not in txt else txt
        txt = txt.replace(
            "{ 'SNDI', 0, 0, SndInfoRead, NULL, NULL, NULL, NULL, NULL, NULL }",
            "{ 'SNDI', 0, 0, SndInfoRead, NULL, NULL, NULL, NULL, SndInfoUnload, NULL }", 1,
        )
    elif rel_posix == "src/SB/Core/x/xNPCBasic.cpp":
        # Retail 60-Hz NPC_entwrap_update resets any frame slower than 25 FPS (dt > 0.04s)
        # down to 0.025s (40 FPS), halving all NPC speeds and timers (including jellyfish
        # anger/shock timing) whenever PSP dips to ~20 FPS. Clamp smoothly at 1/15s instead.
        if "if (dt > 0.06666667f)" not in txt:
            old_clamp = "    if (dt > 0.04f)\n    {\n        dt = 0.025000002f;\n    }"
            old_clamp_crlf = old_clamp.replace("\n", "\r\n")
            new_clamp = "    if (dt > 0.06666667f)\n    {\n        dt = 0.06666667f;\n    }"
            if old_clamp in txt:
                txt = txt.replace(old_clamp, new_clamp, 1)
            elif old_clamp_crlf in txt:
                txt = txt.replace(old_clamp_crlf, new_clamp.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected NPC_entwrap_update dt clamp in xNPCBasic.cpp")
        # Gravity-enabled NPCs collide using NPC_alwaysUseSphere() around model->Mat->pos
        # (previous step position, r=0.75m) while xEntApplyPhysics() accelerates frame->mat.pos
        # at -50 m/s^2. When dt > 0.04s (15-24 FPS), a falling NPC can step below a thin floor
        # mesh in one frame and miss xEntCollideFloor() (e.g. RB02 ROBOT_SLEEPYTIME_NPC_03).
        # Sub-step ONLY physics+collision (dt * 0.5f twice) so AI/anim/timers keep 100% real-time dt.
        if "psp_grav_substep" not in txt:
            old_phys = (
                "    if (pflags & 0x2)\n"
                "    {\n"
                "        xEntApplyPhysics(thisEnt, xscn, dt);\n"
                "    }\n\n"
                "    if (pflags & 0x1)\n"
                "    {\n"
                "        xEntMove(thisEnt, xscn, dt);\n"
                "    }\n\n"
                "    if (ffx != NULL)\n"
                "    {\n"
                "        xFFXApply(this, xscn, dt);\n"
                "    }\n\n"
                "    if (frame != NULL && (flags1.flg_upward & 0x2))\n"
                "    {\n"
                "        frame->dpos.y = MAX(0.0f, frame->dpos.y);\n"
                "        frame->dvel.y = MAX(0.0f, frame->dvel.y);\n"
                "        frame->vel.y = MAX(0.0f, frame->vel.y);\n"
                "        frame->oldvel.y = MAX(0.0f, frame->oldvel.y);\n"
                "        model->Mat->pos.y = MAX(model->Mat->pos.y, frame->oldmat.pos.y);\n"
                "    }\n\n"
                "    if (colFreq < 0)\n"
                "    {\n"
                "        colFreq = colFreqReset;\n\n"
                "        DBG_PStatCont(eNPCPerfEnable);\n"
                "        DBG_PStatOn(eNPCPerfDisable);\n\n"
                "        if (collis == NULL)\n"
                "        {\n"
                "            memset(&g_colrec, 0, sizeof(g_colrec));\n"
                "            collis = &g_colrec;\n"
                "        }\n\n"
                "        collis->chk = flags2.flg_colCheck;\n"
                "        collis->pen = flags2.flg_penCheck;\n\n"
                "        bak_bupdate = bupdate;\n"
                "        bupdate = &NPC_alwaysUseSphere;\n"
                "        xEntCollide(thisEnt, xscn, dt);\n"
                "        bupdate = bak_bupdate;\n\n"
                "        CollideReview();\n\n"
                "        if ((flags1.flg_basenpc & 0x1) == 0)\n"
                "        {\n"
                "            collis = NULL;\n"
                "        }\n\n"
                "        DBG_PStatCont(eNPCPerfDisable);\n"
                "        DBG_PStatOn(eNPCPerfEnable);\n"
                "    }"
            )
            new_phys = (
                "    const bool psp_grav_substep =\n"
                "        (pflags & 0x4) && (pflags & 0x2) && (colFreq < 0) && frame != NULL &&\n"
                "        model != NULL && model->Mat != NULL && dt > 0.04f &&\n"
                "        (frame->vel.y < -0.5f || frame->oldvel.y < -0.5f);\n"
                "    const F32 psp_phys_dt = psp_grav_substep ? (dt * 0.5f) : dt;\n\n"
                "    if (pflags & 0x2)\n"
                "    {\n"
                "        xEntApplyPhysics(thisEnt, xscn, psp_phys_dt);\n"
                "    }\n\n"
                "    if (pflags & 0x1)\n"
                "    {\n"
                "        xEntMove(thisEnt, xscn, psp_phys_dt);\n"
                "    }\n\n"
                "    if (ffx != NULL)\n"
                "    {\n"
                "        xFFXApply(this, xscn, psp_phys_dt);\n"
                "    }\n\n"
                "    if (frame != NULL && (flags1.flg_upward & 0x2))\n"
                "    {\n"
                "        frame->dpos.y = MAX(0.0f, frame->dpos.y);\n"
                "        frame->dvel.y = MAX(0.0f, frame->dvel.y);\n"
                "        frame->vel.y = MAX(0.0f, frame->vel.y);\n"
                "        frame->oldvel.y = MAX(0.0f, frame->oldvel.y);\n"
                "        model->Mat->pos.y = MAX(model->Mat->pos.y, frame->oldmat.pos.y);\n"
                "    }\n\n"
                "    if (colFreq < 0)\n"
                "    {\n"
                "        colFreq = colFreqReset;\n\n"
                "        DBG_PStatCont(eNPCPerfEnable);\n"
                "        DBG_PStatOn(eNPCPerfDisable);\n\n"
                "        if (collis == NULL)\n"
                "        {\n"
                "            memset(&g_colrec, 0, sizeof(g_colrec));\n"
                "            collis = &g_colrec;\n"
                "        }\n\n"
                "        collis->chk = flags2.flg_colCheck;\n"
                "        collis->pen = flags2.flg_penCheck;\n\n"
                "        bak_bupdate = bupdate;\n"
                "        bupdate = &NPC_alwaysUseSphere;\n"
                "        xEntCollide(thisEnt, xscn, psp_phys_dt);\n"
                "        bupdate = bak_bupdate;\n\n"
                "        bool psp_reviewed = false;\n"
                "        if (!psp_grav_substep || (collis->idx > 0) || ((collis->colls[0].flags & 1) != 0))\n"
                "        {\n"
                "            CollideReview();\n"
                "            psp_reviewed = true;\n"
                "        }\n\n"
                "        if (psp_grav_substep && frame != NULL && model != NULL && model->Mat != NULL &&\n"
                "            (pflags & 0x4) && (pflags & 0x2) && (flags2.flg_colCheck || flags2.flg_penCheck))\n"
                "        {\n"
                "            const xMat4x3 psp_frame_oldmat = frame->oldmat;\n"
                "            xVec3Copy(&frame->oldvel, &frame->vel);\n"
                "            frame->oldmat = frame->mat;\n"
                "            xVec3Copy((xVec3*)&model->Mat->pos, &frame->mat.pos);\n"
                "            xEntApplyPhysics(thisEnt, xscn, psp_phys_dt);\n"
                "            if (pflags & 0x1)\n"
                "            {\n"
                "                xEntMove(thisEnt, xscn, psp_phys_dt);\n"
                "            }\n"
                "            if (ffx != NULL)\n"
                "            {\n"
                "                xFFXApply(this, xscn, psp_phys_dt);\n"
                "            }\n"
                "            if (flags1.flg_upward & 0x2)\n"
                "            {\n"
                "                frame->dpos.y = MAX(0.0f, frame->dpos.y);\n"
                "                frame->dvel.y = MAX(0.0f, frame->dvel.y);\n"
                "                frame->vel.y = MAX(0.0f, frame->vel.y);\n"
                "                frame->oldvel.y = MAX(0.0f, frame->oldvel.y);\n"
                "                model->Mat->pos.y = MAX(model->Mat->pos.y, frame->oldmat.pos.y);\n"
                "            }\n"
                "            if (collis == NULL)\n"
                "            {\n"
                "                memset(&g_colrec, 0, sizeof(g_colrec));\n"
                "                collis = &g_colrec;\n"
                "            }\n"
                "            collis->chk = flags2.flg_colCheck;\n"
                "            collis->pen = flags2.flg_penCheck;\n"
                "            bak_bupdate = bupdate;\n"
                "            bupdate = &NPC_alwaysUseSphere;\n"
                "            xEntCollide(thisEnt, xscn, psp_phys_dt);\n"
                "            bupdate = bak_bupdate;\n"
                "            frame->oldmat = psp_frame_oldmat;\n"
                "            if (!psp_reviewed || (collis->idx > 0) || ((collis->colls[0].flags & 1) != 0))\n"
                "            {\n"
                "                CollideReview();\n"
                "            }\n"
                "        }\n\n"
                "        if ((flags1.flg_basenpc & 0x1) == 0)\n"
                "        {\n"
                "            collis = NULL;\n"
                "        }\n\n"
                "        DBG_PStatCont(eNPCPerfDisable);\n"
                "        DBG_PStatOn(eNPCPerfEnable);\n"
                "    }"
            )
            old_phys_crlf = old_phys.replace("\n", "\r\n")
            if old_phys in txt:
                txt = txt.replace(old_phys, new_phys, 1)
            elif old_phys_crlf in txt:
                txt = txt.replace(old_phys_crlf, new_phys.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected xNPCBasic::Process physics block in xNPCBasic.cpp")
    elif rel_posix == "src/SB/Game/zNPCGoalDuplotron.h":
        # Preserve the four-byte field/layout while retaining fractional ticks.
        if "F32 cnt_destruct;" not in txt:
            if txt.count("S32 cnt_destruct;") != 1:
                raise ValueError("Expected Duplotron countdown field")
            txt = txt.replace("S32 cnt_destruct;", "F32 cnt_destruct;", 1)
    elif rel_posix == "src/SB/Game/zNPCGoalDuplotron.cpp":
        if "psp_duplotron_countdown" not in txt:
            pattern = (r"S32 zNPCGoalDuploLive::SDS_Countdown\(F32 dt\)\s*\{.*?"
                       r"\n\}\s*(?=void zNPCGoalDuploLive::SDS_StartExplode)")
            match = re.search(pattern, txt, re.S)
            if match is None or "cnt_destruct--;" not in match.group():
                raise ValueError("Expected Duplotron frame countdown")
            replacement = '''S32 zNPCGoalDuploLive::SDS_Countdown(F32 dt)
{
    zNPCDuplotron* npc = (zNPCDuplotron*)psyche->clt_owner;
    const F32 heat = 1.0f - cnt_destruct / 180.0f;
    const unsigned events = psp_duplotron_countdown(cnt_destruct, dt);
    for (unsigned i = 0; i < 4; ++i)
        if (events & (1u << i)) npc->SndPlayRandom(NPC_STYP_WARNBANG);
    if (events & 0x10) SDS_StartExplode();
    npc->VFXOverheat(dt, heat);
    npc->VFXCycleLights(dt, 1);
    return (events & 0x10) != 0;
}

'''
            txt = txt[:match.start()] + replacement + txt[match.end():]
            txt = '#include "psp_duplotron_timing.h"\n' + txt
    elif rel_posix == "src/SB/Game/zNPCTypeAmbient.h":
        # Keep the original four-byte field/layout, but retain fractional anger
        # ticks so low/high and variable FPS all follow the 60-Hz reference time.
        txt = txt.replace("S32 cnt_angerLevel;", "F32 cnt_angerLevel;", 1)
    elif rel_posix == "src/SB/Game/zNPCTypeAmbient.cpp":
        if "const F32 anger_step =" not in txt:
            anchor = "    dst_sq = npc->XYZDstSqToPlayer(NULL);"
            if (txt.count(anchor) != 1 or txt.count("npc->cnt_angerLevel++;") != 1 or
                    txt.count("npc->cnt_angerLevel--;") != 1):
                raise ValueError("Expected one Jelly anger accumulator")
            txt = txt.replace(
                anchor,
                anchor + "\n    const F32 anger_step = f > 0.0f ? f * 60.0f : 0.0f;",
                1,
            )
            txt = txt.replace("npc->cnt_angerLevel++;", "npc->cnt_angerLevel += anger_step;", 1)
            txt = txt.replace("npc->cnt_angerLevel--;", "npc->cnt_angerLevel -= anger_step;", 1)
    elif rel_posix == "src/SB/Game/zTalkBox.h":
        # CodeWarrior stored enum trigger_pads_enum (0=TP_NEVER, 1=TP_TRAPPED, 2=TP_ACTIVE)
        # in `bool trigger_pads : 8`; GCC 15 assumes bool is strictly 0/1 and constant-folds
        # `tp == TP_ACTIVE` to false, breaking all door/NPC/sign R1 prompts.
        txt = txt.replace("bool trigger_pads : 8;", "U8 trigger_pads;", 1)
    elif rel_posix == "src/SB/Game/zTalkBox.cpp":
        # Reserve the context even for missing/invalid audio, otherwise the next
        # layout tag reuses its bytes and trigger_sound reads overwritten fields.
        txt = txt.replace(
            "        sound_context* c = (sound_context*)j.context;",
            "        sound_context* c = (sound_context*)j.context;\n"
            "        memset(c, 0, sizeof(*c));\n"
            "        j.context_size = sizeof(*c);", 1,
        )
        txt = txt.replace(
            "        if (c->id == 0 || !xSTGetAssetInfo(c->id, &ainfo))\n        {\n            return;\n        }",
            "        if (c->id == 0 || !xSTGetAssetInfo(c->id, &ainfo) || !ainfo.typeref)\n"
            "        {\n            c->id = 0;\n            return;\n        }", 1,
        )
        txt = txt.replace(
            "        else\n        {\n            return;\n        }\n\n        j.context_size = sizeof(sound_context);",
            "        else\n        {\n            c->id = 0;\n            return;\n        }\n\n        j.context_size = sizeof(sound_context);", 1,
        )
        txt = txt.replace(
            "            if (npc)\n            {\n                npc->SpeakStart(c.id, 0, c.anim - 1);",
            '            psp_port_trace_dialogue_sound(c.id, c.speaker, c.anim - 1, npc ? "npc" : (player ? "player" : "none"));\n'
            "            if (npc)\n            {\n                npc->SpeakStart(c.id, 0, c.anim - 1);", 1,
        )
        # PS2/PSP talkbox links (DB04/BB03/HB05/HB07 READYSETGO_TALKBOX_01 Exit Level)
        # listen for eEventPadPressTriangle (0x42). iPad already delivers native PS2
        # XPAD_BUTTON_TRIANGLE/SQUARE bits during trapped talkboxes, so undo the GC swap.
        old_tpads = (
            "        if ((pressed & XPAD_BUTTON_SQUARE) != 0)\n"
            "        {\n"
            "            trigger(eEventPadPressTriangle);\n"
            "        }\n"
            "        if ((pressed & XPAD_BUTTON_TRIANGLE) != 0)\n"
            "        {\n"
            "            trigger(eEventPadPressSquare);\n"
            "        }"
        )
        new_tpads = (
            "        if ((pressed & XPAD_BUTTON_SQUARE) != 0)\n"
            "        {\n"
            "            trigger(eEventPadPressSquare);\n"
            "        }\n"
            "        if ((pressed & XPAD_BUTTON_TRIANGLE) != 0)\n"
            "        {\n"
            "            trigger(eEventPadPressTriangle);\n"
            "        }"
        )
        if old_tpads in txt:
            txt = txt.replace(old_tpads, new_tpads, 1)
        elif old_tpads.replace("\n", "\r\n") in txt:
            txt = txt.replace(old_tpads.replace("\n", "\r\n"), new_tpads.replace("\n", "\r\n"), 1)
        elif new_tpads not in txt and new_tpads.replace("\n", "\r\n") not in txt:
            raise ValueError("Expected trigger_pads Square/Triangle site in zTalkBox.cpp")
        # When a conversation starts via eEventStartConversation (npc == NULL), capture the
        # first slave NPC bound via MasterTellSlaves so default-speaker lines (c.speaker == 2)
        # still route to npc->SpeakStart() and drive facial/jaw animation.
        txt = txt.replace(
            "        if (starting)\n        {\n            npc->SpeakBegin();\n        }",
            "        if (starting)\n        {\n            if (this->npc == NULL) this->npc = npc;\n            npc->SpeakBegin();\n        }",
            1,
        ).replace(
            "        if (starting)\r\n        {\r\n            npc->SpeakBegin();\r\n        }",
            "        if (starting)\r\n        {\r\n            if (this->npc == NULL) this->npc = npc;\r\n            npc->SpeakBegin();\r\n        }",
            1,
        )
        if "psp_talkbox_refresh_loc" not in txt:
            txt = txt.replace("\r\n", "\n")
            txt = txt.replace(
                '#include "zBase.h"\n',
                '#include "zBase.h"\n#include "zScene.h"\n#include <stdint.h>\n'
                'static U32 s_psp_pending_talk_id = 0;\n'
                'static U32 s_psp_active_talk_ids[16];\n'
                'static U32 s_psp_active_talk_id_count = 0;\n'
                'extern "C" void psp_talkbox_note_pending_text_id(uint32_t id) { s_psp_pending_talk_id = id; }\n',
                1,
            )
            txt = txt.replace(
                "    set_text((const char*)(ta + 1));\n}",
                "    s_psp_pending_talk_id = id;\n    set_text((const char*)(ta + 1));\n}",
                1,
            )
            txt = txt.replace(
                "    if (s)\n    {\n        d.set_text(s);\n    }\n    else\n    {\n        d.clear_text();\n    }\n\n    d.refresh();\n\n    if (shared.active != this)",
                "    const U32 psp_tid = s_psp_pending_talk_id;\n"
                "    s_psp_pending_talk_id = 0;\n"
                "    if (s)\n    {\n        d.set_text(s);\n    }\n    else\n    {\n        d.clear_text();\n    }\n\n    d.refresh();\n\n    if (shared.active != this)",
                1,
            )
            txt = txt.replace(
                "    if (shared.active != this)\n    {\n        return;\n    }\n\n    if (shared.state)",
                "    if (shared.active != this)\n    {\n        return;\n    }\n\n"
                "    if (s && psp_tid != 0)\n    {\n"
                "        s_psp_active_talk_ids[0] = psp_tid;\n"
                "        s_psp_active_talk_id_count = 1u;\n"
                "    }\n    else\n    {\n        s_psp_active_talk_id_count = 0u;\n"
                "    }\n\n"
                "    if (shared.state)",
                1,
            )
            txt = txt.replace(
                "    add_text((const char*)(a + 1));\n}",
                "    if (shared.active == this && s_psp_active_talk_id_count < 16u)\n"
                "    {\n        s_psp_active_talk_ids[s_psp_active_talk_id_count++] = textID;\n    }\n"
                "    add_text((const char*)(a + 1));\n}",
                1,
            )
            txt = txt.replace(
                "void ztalkbox::start_talk(const char* s, callback* cb, zNPCCommon* npc)\n{\n    this->npc = npc;\n\n    if (shared.active)\n    {\n        shared.active->stop_talk();\n    }",
                "void ztalkbox::start_talk(const char* s, callback* cb, zNPCCommon* npc)\n{\n"
                "    const U32 psp_tid = s_psp_pending_talk_id;\n"
                "    s_psp_pending_talk_id = 0;\n"
                "    this->npc = npc;\n\n    if (shared.active)\n    {\n        shared.active->stop_talk();\n    }\n"
                "    if (s && psp_tid != 0)\n    {\n"
                "        s_psp_active_talk_ids[0] = psp_tid;\n"
                "        s_psp_active_talk_id_count = 1u;\n"
                "    }\n    else\n    {\n        s_psp_active_talk_id_count = 0u;\n"
                "    }",
                1,
            )
            txt = txt.replace(
                "    xTextAsset* ta = (xTextAsset*)xSTFindAsset(text_id, NULL);\n    if (ta)\n    {\n        start_talk((const char*)(ta + 1), cb, npc);\n    }",
                "    xTextAsset* ta = (xTextAsset*)xSTFindAsset(text_id, NULL);\n    if (ta)\n    {\n        s_psp_pending_talk_id = text_id;\n        start_talk((const char*)(ta + 1), cb, npc);\n    }",
                1,
            )
            txt = txt.replace(
                "        shared.state = NULL;\n        deactivate();\n        shared.sounds.clear();",
                "        shared.state = NULL;\n        s_psp_active_talk_id_count = 0u;\n        deactivate();\n        shared.sounds.clear();",
                1,
            )
            txt = txt.replace(
                "    shared.stream_locked[0] = 0;\n    shared.lt.clear();\n}",
                "    shared.stream_locked[0] = 0;\n    s_psp_active_talk_id_count = 0u;\n    s_psp_pending_talk_id = 0;\n    shared.lt.clear();\n}",
                1,
            )
            txt += (
                '\nextern "C" void psp_talkbox_refresh_loc(void)\n{\n'
                "    zScene* scn = globals.sceneCur;\n"
                "    if (scn && scn->baseCount[eBaseTypeTalkBox] > 0u)\n"
                "    {\n"
                "        for (U32 i = 0; i < scn->num_base; ++i)\n"
                "        {\n"
                "            if (scn->base[i] && scn->base[i]->baseType == eBaseTypeTalkBox)\n"
                "            {\n"
                "                ztalkbox* tb = (ztalkbox*)scn->base[i];\n"
                "                if (tb->asset)\n"
                "                {\n"
                "                    tb->prompt.skip = load_text(tb->asset->prompt.skip);\n"
                "                    tb->prompt.noskip = load_text(tb->asset->prompt.noskip);\n"
                "                    tb->prompt.quit = load_text(tb->asset->prompt.quit);\n"
                "                    tb->prompt.noquit = load_text(tb->asset->prompt.noquit);\n"
                "                    tb->prompt.yesno = load_text(tb->asset->prompt.yesno);\n"
                "                }\n"
                "            }\n"
                "        }\n"
                "    }\n"
                "    if (!shared.active) return;\n"
                "    if (s_psp_active_talk_id_count > 0u && shared.active->dialog_box != NULL)\n"
                "    {\n"
                "        ztextbox& d = *shared.active->dialog_box;\n"
                "        S32 target_page = 0;\n"
                "        S32 bj = 0;\n"
                "        S32 old_js = shared.lt.jots_size();\n"
                "        while (bj < shared.begin_jot && bj < old_js)\n"
                "        {\n"
                "            S32 sz = 0;\n"
                "            d.tb.yextent(d.tb.bounds.h, sz, shared.lt, bj, -1);\n"
                "            if (sz <= 0) break;\n"
                "            bj += sz;\n"
                "            ++target_page;\n"
                "        }\n"
                "        d.clear_text();\n"
                "        for (U32 k = 0; k < s_psp_active_talk_id_count; ++k)\n"
                "        {\n"
                "            d.add_text(s_psp_active_talk_ids[k]);\n"
                "        }\n"
                "        d.refresh();\n"
                "        shared.lt.refresh(d.tb, true);\n"
                "        S32 new_js = shared.lt.jots_size();\n"
                "        S32 nbj = 0;\n"
                "        S32 page_sz = 0;\n"
                "        for (S32 p = 0; p <= target_page; ++p)\n"
                "        {\n"
                "            page_sz = 0;\n"
                "            if (nbj >= new_js) break;\n"
                "            d.tb.yextent(d.tb.bounds.h, page_sz, shared.lt, nbj, -1);\n"
                "            if (page_sz == 0) page_sz = 1;\n"
                "            if (p < target_page && nbj + page_sz < new_js)\n"
                "                nbj += page_sz;\n"
                "            else\n"
                "                break;\n"
                "        }\n"
                "        shared.begin_jot = nbj;\n"
                "        shared.page_end_jot = (nbj + page_sz <= new_js) ? (nbj + page_sz) : new_js;\n"
                "        shared.end_jot = shared.page_end_jot;\n"
                "    }\n"
                "    refresh_prompts();\n"
                "    if (shared.active->prompt_box) shared.active->prompt_box->flag.dirty = true;\n"
                "    if (shared.active->quit_box) shared.active->quit_box->flag.dirty = true;\n"
                "}\n"
            )
    elif rel_posix == "src/SB/Game/zTextBox.cpp":
        if "psp_textbox_refresh_loc" not in txt:
            txt = txt.replace("\r\n", "\n")
            txt = txt.replace(
                '#include "xTextAsset.h"\n',
                '#include "xTextAsset.h"\n'
                "namespace {\n"
                "    struct PspTbSegTrack { ztextbox* tb; U32 ids[16]; U32 count; };\n"
                "    static PspTbSegTrack s_psp_tb_tracks[64];\n"
                "    static U32 s_psp_tb_pending_id = 0;\n"
                "    static PspTbSegTrack* psp_tb_find(ztextbox* tb, bool create) {\n"
                "        PspTbSegTrack* free_slot = NULL;\n"
                "        for (U32 i = 0; i < 64u; ++i) {\n"
                "            if (s_psp_tb_tracks[i].tb == tb) return &s_psp_tb_tracks[i];\n"
                "            if (!free_slot && s_psp_tb_tracks[i].tb == NULL) free_slot = &s_psp_tb_tracks[i];\n"
                "        }\n"
                "        if (create && free_slot) {\n"
                "            memset(free_slot, 0, sizeof(*free_slot));\n"
                "            free_slot->tb = tb;\n"
                "            return free_slot;\n"
                "        }\n"
                "        return NULL;\n"
                "    }\n"
                "    static void psp_tb_clear(ztextbox* tb) {\n"
                "        PspTbSegTrack* tr = psp_tb_find(tb, false);\n"
                "        if (tr) { memset(tr->ids, 0, sizeof(tr->ids)); tr->count = 0u; }\n"
                "    }\n"
                "    static void psp_tb_record(ztextbox* tb, U32 idx, U32 id) {\n"
                "        if (idx >= 16u) return;\n"
                "        PspTbSegTrack* tr = psp_tb_find(tb, id != 0u);\n"
                "        if (!tr) return;\n"
                "        tr->ids[idx] = id;\n"
                "        if (idx + 1u > tr->count) tr->count = idx + 1u;\n"
                "    }\n"
                "}\n",
                1,
            )
            txt = txt.replace(
                "    reset();\n}",
                "    psp_tb_clear(this);\n    reset();\n}",
                1,
            )
            txt = txt.replace(
                "        ta++;\n        set_text((char*)ta);",
                "        ta++;\n        clear_text();\n        s_psp_tb_pending_id = id;\n        add_text((char*)ta);\n        s_psp_tb_pending_id = 0;",
                1,
            )
            txt = txt.replace(
                "    segments[segments_size] = s;\n    segments_size++;\n\n    flag.dirty = true;",
                "    if (segments_size >= 16u) { return; }\n"
                "    segments[segments_size] = s;\n"
                "    psp_tb_record(this, segments_size, s_psp_tb_pending_id);\n"
                "    segments_size++;\n\n    flag.dirty = true;",
                1,
            )
            txt = txt.replace(
                "    if (ta)\n    {\n        add_text(xTextAssetGetText(ta));\n    }",
                "    if (ta)\n    {\n        s_psp_tb_pending_id = id;\n        add_text(xTextAssetGetText(ta));\n        s_psp_tb_pending_id = 0;\n    }",
                1,
            )
            txt = txt.replace(
                "void ztextbox::clear_text()\n{\n    segments_size = 0;\n    flag.dirty = true;\n}",
                "void ztextbox::clear_text()\n{\n    segments_size = 0;\n    psp_tb_clear(this);\n    flag.dirty = true;\n}",
                1,
            )
            txt += (
                '\nextern "C" void psp_textbox_refresh_loc(void* tb_ptr)\n{\n'
                "    if (!tb_ptr) return;\n"
                "    ztextbox& e = *(ztextbox*)tb_ptr;\n"
                "    PspTbSegTrack* tr = psp_tb_find(&e, false);\n"
                "    if (tr && tr->count > 0u && tr->count == e.segments_size)\n"
                "    {\n"
                "        for (U32 k = 0; k < tr->count; ++k)\n"
                "        {\n"
                "            if (tr->ids[k] != 0u)\n"
                "            {\n"
                "                xTextAsset* ta = (xTextAsset*)xSTFindAsset(tr->ids[k], NULL);\n"
                "                if (ta) e.segments[k] = xTextAssetGetText(ta);\n"
                "            }\n"
                "        }\n"
                "    }\n"
                "    e.flag.dirty = true;\n"
                "}\n"
            )
    elif rel_posix == "src/SB/Game/zTaskBox.cpp":
        if "psp_talkbox_note_pending_text_id" not in txt:
            txt = txt.replace("\r\n", "\n")
            txt = txt.replace(
                '#include "zTaskBox.h"\n',
                '#include "zTaskBox.h"\n#include <stdint.h>\nextern "C" void psp_talkbox_note_pending_text_id(uint32_t id);\n',
                1,
            )
            txt = txt.replace(
                "    return (const char*)((xTextAsset*)asset + 1);",
                "    psp_talkbox_note_pending_text_id(id);\n    return (const char*)((xTextAsset*)asset + 1);",
                1,
            )
    elif rel_posix == "src/SB/Game/zCombo.cpp":
        if "psp_combo_refresh_loc" not in txt:
            txt = txt.replace("\r\n", "\n")
            txt = txt.replace(
                '#include "xTextAsset.h"\n',
                '#include "xTextAsset.h"\n#include <string.h>\n',
                1,
            )
            txt = txt.replace(
                "            strcpy(comboHUD->w.text, xTextAssetGetText(comboReward[toShow].textAsset));",
                "            if (comboReward[toShow].textAsset != NULL)\n"
                "            {\n"
                "                const char* psp_ct = xTextAssetGetText(comboReward[toShow].textAsset);\n"
                "                strncpy(comboHUD->w.text, psp_ct, sizeof(comboHUD->w.text) - 1);\n"
                "                comboHUD->w.text[sizeof(comboHUD->w.text) - 1] = '\\0';\n"
                "            }",
                1,
            )
            txt += (
                '\nextern "C" void psp_combo_refresh_loc(void)\n{\n'
                "    for (S32 i = 0; i < 16; ++i)\n"
                "    {\n"
                "        U32 id = xStrHash(comboReward[i].textName);\n"
                "        comboReward[i].textAsset = (xTextAsset*)xSTFindAsset(id, 0);\n"
                "    }\n"
                "    if (comboHUD != NULL && comboHUD->w.text[0] != '\\0')\n"
                "    {\n"
                "        S32 toShow = (comboCounter >= 16) ? 15 : comboCounter;\n"
                "        if (toShow >= 0 && comboReward[toShow].textAsset != NULL)\n"
                "        {\n"
                "            const char* psp_ct = xTextAssetGetText(comboReward[toShow].textAsset);\n"
                "            strncpy(comboHUD->w.text, psp_ct, sizeof(comboHUD->w.text) - 1);\n"
                "            comboHUD->w.text[sizeof(comboHUD->w.text) - 1] = '\\0';\n"
                "        }\n"
                "    }\n"
                "}\n"
            )
    elif rel_posix == "src/SB/Game/zEntPlayerBungeeState.cpp":
        # Gameplay Square/Triangle are swapped at iPad; retain physical Triangle
        # for detach, matching the in-game bungee prompt (GC B in the original).
        txt = txt.replace(
            "if (globals.pad0->pressed & XPAD_BUTTON_TRIANGLE && !dying && !detaching &&",
            "if (globals.pad0->pressed & XPAD_BUTTON_SQUARE && !dying && !detaching &&",
            1,
        )
    elif rel_posix == "src/SB/Game/zNPCTypeVillager.cpp":
        # SpeakBegin() queues NPC_GOAL_SPEAK into pendgoal; some dialogues (e.g. Plankton's
        # HB01 street intro) also drive {sound:...;speaker=...} directly without SpeakBegin().
        # Force NPC_GOAL_SPEAK immediately if not already in TALK/SPEAK so jawdata attaches.
        txt = txt.replace(
            "    xGoal* goal = this->psy_instinct->GetCurGoal();\n    switch (goal->GetID())",
            "    xGoal* goal = this->psy_instinct->GetCurGoal();\n"
            "    if (!goal || (goal->GetID() != NPC_GOAL_TALK && goal->GetID() != NPC_GOAL_SPEAK))\n"
            "    {\n"
            "        if (this->psy_instinct->pendgoal == NULL) this->psy_instinct->GoalSet(NPC_GOAL_SPEAK, 1);\n"
            "        this->psy_instinct->ForceTran(0.0f, NULL);\n"
            "        goal = this->psy_instinct->GetCurGoal();\n"
            "    }\n"
            "    if (!goal) return;\n"
            "    switch (goal->GetID())",
            1,
        ).replace(
            "    xGoal* goal = this->psy_instinct->GetCurGoal();\r\n    switch (goal->GetID())",
            "    xGoal* goal = this->psy_instinct->GetCurGoal();\r\n"
            "    if (!goal || (goal->GetID() != NPC_GOAL_TALK && goal->GetID() != NPC_GOAL_SPEAK))\r\n"
            "    {\r\n"
            "        if (this->psy_instinct->pendgoal == NULL) this->psy_instinct->GoalSet(NPC_GOAL_SPEAK, 1);\r\n"
            "        this->psy_instinct->ForceTran(0.0f, NULL);\r\n"
            "        goal = this->psy_instinct->GetCurGoal();\r\n"
            "    }\r\n"
            "    if (!goal) return;\r\n"
            "    switch (goal->GetID())",
            1,
        )
        # GCC Itanium ABI places vptr at offset 0 of polymorphic zNPCNewsFish/xNPCBasic;
        # globals.updateMgr->ent[] stores xEnt* (offset +4).
        old_nf_cb = "xUpdateCull_SetCB(globals.updateMgr, this, xUpdateCull_AlwaysTrueCB, NULL);"
        new_nf_cb = "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)this, xUpdateCull_AlwaysTrueCB, NULL);"
        if new_nf_cb not in txt:
            if old_nf_cb not in txt:
                raise ValueError("Expected zNPCNewsFish xUpdateCull_SetCB anchor")
            txt = txt.replace(old_nf_cb, new_nf_cb, 1)
        if "psp_bubbud_single_pass" not in txt and "RpAtomic* NPC_BubBud_RenderCB(RpAtomic* atomic)" in txt:
            txt_lf = txt.replace("\r\n", "\n")
            old_bb_extra = (
                "    if (xEntIsVisible(this) && !(this->model->Flags & 0x400))\n"
                "    {\n"
                "        RwCullMode old_cull_mode;\n"
            )
            new_bb_extra = (
                "    if (xEntIsVisible(this) && !(this->model->Flags & 0x400) && !iModelCull(this->model->Data, this->model->Mat))\n"
                "    {\n"
                "        // Ensure LOD atomics (e.g. bubble_buddy_bind_LOD1 activated by --fix-broken-lodt)\n"
                "        // inherit NPC_BubBud_RenderCB instead of rendering opaque via AtomicDefaultRenderCallBack.\n"
                "        if (this->model->Data != NULL && this->model->Data->renderCallBack != NPC_BubBud_RenderCB)\n"
                "        {\n"
                "            this->model->Data->renderCallBack = NPC_BubBud_RenderCB;\n"
                "        }\n"
                "        RwCullMode old_cull_mode;\n"
            )
            old_bb_cb = (
                "RpAtomic* NPC_BubBud_RenderCB(RpAtomic* atomic)\n"
                "{\n"
                "    bb_env_texture = xStrHash(\"rainbowfilm_smooth32\");\n"
                "    bb_fresnel_texture = xStrHash(\"gloss_edge\");\n\n"
                "    F32 fade = zNPCBubbleBuddy::alf_currBubBud;\n\n"
                "    if (zNPCBubbleBuddy::rast_fresnel != 0)\n"
                "    {\n"
                "        iModelSetMaterialAlpha(atomic, (S32)(fade * 127.5f + 0.5f));\n"
                "        gFXSurfaceFlags = 0x10;\n"
                "        xFXAtomicEnvMapSetup(atomic, bb_fresnel_texture, fade);\n"
                "        gFXSurfaceFlags = 0;\n"
                "        (*gAtomicRenderCallBack)(atomic);\n"
                "    }\n\n"
                "    if (zNPCBubbleBuddy::rast_enviro != 0)\n"
                "    {\n"
                "        iModelSetMaterialAlpha(atomic, (S32)(fade * 127.5f + 0.5f));\n"
                "        AtomicDisableMatFX(atomic);\n"
                "        gFXSurfaceFlags = 0x10;\n"
                "        xFXAtomicEnvMapSetup(atomic, bb_env_texture, fade);\n"
                "        gFXSurfaceFlags = 0;\n"
                "        (*gAtomicRenderCallBack)(atomic);\n"
                "    }\n\n"
                "    return atomic;\n"
                "}"
            )
            new_bb_cb = (
                "RpAtomic* NPC_BubBud_RenderCB(RpAtomic* atomic)\n"
                "{\n"
                "    // psp_bubbud_single_pass: PSP GU does not render MatFX env_tex; avoid drawing\n"
                "    // Bubble Buddy twice per cull mode with repeated xSTFindAsset/MatFX setup.\n"
                "    if (zNPCBubbleBuddy::rast_fresnel != 0 || zNPCBubbleBuddy::rast_enviro != 0)\n"
                "    {\n"
                "        F32 fade = zNPCBubbleBuddy::alf_currBubBud;\n"
                "        iModelSetMaterialAlpha(atomic, (S32)(fade * 127.5f + 0.5f));\n"
                "        (*gAtomicRenderCallBack)(atomic);\n"
                "    }\n"
                "    return atomic;\n"
                "}"
            )
            if old_bb_extra in txt_lf and old_bb_cb in txt_lf:
                txt = txt_lf.replace(old_bb_extra, new_bb_extra, 1).replace(old_bb_cb, new_bb_cb, 1)
            else:
                raise ValueError("Expected zNPCBubbleBuddy RenderExtra/RenderCB anchors")
        # Tag ground-moving villagers (flg_move & 2, not flying/swimming flg_move & 4) on their
        # simple shadow cache so xShadowManager_Render skips ground villager blob shadows while
        # preserving shadows for flying/swimming/falling villagers (B101, NewsFish), jellyfish,
        # bosses, Tikis, boulders, and the player.
        if "0x8000u" not in txt and "void zNPCVillager::Reset()" in txt:
            txt_lf = txt.replace("\r\n", "\n")
            old_vil_rst = "void zNPCVillager::Reset()\n{\n    NPCConfig* cfg;\n\n    zNPCCommon::Reset();"
            if old_vil_rst not in txt_lf:
                raise ValueError("Expected zNPCVillager::Reset anchor in zNPCTypeVillager.cpp")
            txt = txt_lf.replace(
                old_vil_rst,
                "void zNPCVillager::Reset()\n"
                "{\n"
                "    NPCConfig* cfg;\n\n"
                "    zNPCCommon::Reset();\n"
                "    if ((flg_move & 2) && !(flg_move & 4))\n"
                "    {\n"
                "        simpShadow_embedded.flags |= 0x8000u;\n"
                "    }",
                1,
            )
    elif rel_posix == "src/SB/Game/zDispatcher.cpp":
        # Vanilla SM02.HIP bug: RACE_START_TRIG (0xB0F2512B) fires eEventPlayMusic with track=2
        # (music_02_bb_44) before SLIDE_MUSIC_ON_TRIG_01 (track=15, music_15_slide_44) in the same
        # frame, occupying sMusicQueueData[0] and dropping slide music during Mrs. Puff's race.
        if "0xB0F2512BU" not in txt:
            txt_lf = txt.replace("\r\n", "\n")
            old_zdsp_sig = "static S32 ZDSP_elcb_event(xBase*, xBase* xb, U32 toEvent, const F32* toParam, xBase* toParamWidget)\n{"
            new_zdsp_sig = "static S32 ZDSP_elcb_event(xBase* from, xBase* xb, U32 toEvent, const F32* toParam, xBase* toParamWidget)\n{"
            old_zdsp_music = (
                "    case eEventPlayMusic:\n"
                "        zMusicNotifyEvent(toParam, toParamWidget);\n"
                "        break;"
            )
            new_zdsp_music = (
                "    case eEventPlayMusic:\n"
                "        if (globals.sceneCur && globals.sceneCur->sceneID == 'SM02' &&\n"
                "            from && from->id == 0xB0F2512BU && toParam && (S32)toParam[0] == 2)\n"
                "        {\n"
                "            F32 slideParam[4] = { 15.0f, toParam[1], toParam[2], toParam[3] };\n"
                "            zMusicNotifyEvent(slideParam, toParamWidget);\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            zMusicNotifyEvent(toParam, toParamWidget);\n"
                "        }\n"
                "        break;"
            )
            if txt_lf.count(old_zdsp_sig) != 1 or txt_lf.count(old_zdsp_music) != 1:
                raise ValueError("Expected ZDSP_elcb_event eEventPlayMusic anchors")
            txt = txt_lf.replace(old_zdsp_sig, new_zdsp_sig, 1).replace(old_zdsp_music, new_zdsp_music, 1)
    elif rel_posix == "src/SB/Core/x/xSFX.cpp":
        # Vanilla bfbb-zcanann bug (e.g. RB01 UI_TIMER_TICK_SFX shared by two timed
        # challenges with looping xylo_1_loop): xSFXPlay overwrites t->sndID without
        # stopping the active voice, stranding an unstoppable looping handle; xSFXReset
        # likewise leaves a running voice behind.
        txt_lf = txt.replace("\r\n", "\n")
        if "psp_xsfx_stop_active_before_play" not in txt_lf:
            old_sfx_reset = (
                "void xSFXReset(xSFX* sfx)\n"
                "{\n"
                "    xBaseReset(sfx, sfx->asset);\n"
                "}"
            )
            new_sfx_reset = (
                "void xSFXReset(xSFX* sfx)\n"
                "{\n"
                "    if (sfx->sndID != 0 && !(sfx->asset->flagsSFX & 0x200))\n"
                "    {\n"
                "        xSFXStop(sfx);\n"
                "        sfx->asset->flagsSFX &= (U16)~0x1000;\n"
                "    }\n"
                "    xBaseReset(sfx, sfx->asset);\n"
                "}"
            )
            old_sfx_play = (
                "static void xSFXPlay(xSFX* t)\n"
                "{\n"
                "    st_PKR_ASSET_TOCINFO ainfo;\n"
                "    U32 converted_flags = xSFXConvertFlags(t->asset->flagsSFX);"
            )
            new_sfx_play = (
                "static void xSFXPlay(xSFX* t)\n"
                "{\n"
                "    // psp_xsfx_stop_active_before_play: prevent orphaned looping voices\n"
                "    if (t->sndID != 0)\n"
                "    {\n"
                "        if (xSndIDIsPlaying(t->sndID))\n"
                "        {\n"
                "            xSFXStop(t);\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            t->sndID = 0;\n"
                "        }\n"
                "    }\n"
                "    st_PKR_ASSET_TOCINFO ainfo;\n"
                "    U32 converted_flags = xSFXConvertFlags(t->asset->flagsSFX);"
            )
            if txt_lf.count(old_sfx_reset) != 1 or txt_lf.count(old_sfx_play) != 1:
                raise ValueError("Expected xSFXReset/xSFXPlay anchors in xSFX.cpp")
            txt = txt_lf.replace(old_sfx_reset, new_sfx_reset, 1).replace(old_sfx_play, new_sfx_play, 1)
    elif rel_posix == "src/SB/Game/zMusic.cpp":
        # Vanilla bfbb-zcanann bug (e.g. JF02/JF04 slide music after respawn or revisiting):
        # 1) zMusicInit/zMusicKill never clear sMusicLastEnum/sMusicQueueData/sMusicTimer,
        #    leaving stale enum 15 so subsequent eEventPlayMusic(15) triggers are dropped.
        # 2) zMusicReset/zGameSetup queue default situation 0 in sMusicQueueData[0], causing
        #    same-frame eEventPlayMusic triggers (slide/ambush) to be rejected while
        #    sMusicQueueData[0] != NULL or sMusicLastEnum[0] == reqEnum.
        txt_lf = txt.replace("\r\n", "\n")
        if "psp_zmusic_override_default_queue" not in txt_lf:
            old_m_decl = "static S32 sMusicLastEnum[TRACK_COUNT] = { 0.0f, 0.0f };"
            new_m_decl = "static S32 sMusicLastEnum[TRACK_COUNT] = { -1, -1 };"
            old_m_init = (
                "    for (int i = 0; i < sizeof(sMusicTrack) / sizeof(sMusicTrack[0]); i++)\n"
                "    {\n"
                "        sMusicTrack[i].snd_id = 0;\n"
                "        sMusicTrack[i].loop = 0;\n"
                "        sMusicTrack[i].situation = 0;\n"
                "    }"
            )
            new_m_init = (
                "    for (int i = 0; i < sizeof(sMusicTrack) / sizeof(sMusicTrack[0]); i++)\n"
                "    {\n"
                "        sMusicTrack[i].snd_id = 0;\n"
                "        sMusicTrack[i].loop = 0;\n"
                "        sMusicTrack[i].situation = 0;\n"
                "        sMusicLastEnum[i] = -1;\n"
                "        sMusicQueueData[i] = NULL;\n"
                "        sMusicTimer[i] = 0.0f;\n"
                "    }"
            )
            old_m_case7 = (
                "    case 7:\n"
                "        snd_enum = sMusicLastEnum[0];\n"
                "        break;"
            )
            new_m_case7 = (
                "    case 7:\n"
                "        snd_enum = (sMusicLastEnum[0] >= 0) ? sMusicLastEnum[0] : getCurrLevelMusicEnum();\n"
                "        break;"
            )
            old_m_notify = (
                "    if ((S32)toParam[0] != sMusicLastEnum[s->track] && sMusicQueueData[s->track] == NULL &&\n"
                "        (s->countMax == 0 || s->count < s->countMax) && !(s->delay > s->elapsedTime))\n"
                "    {\n"
                "        sMusicTimer[s->track] = s->punchDelay;\n"
                "        sMusicQueueData[s->track] = s;\n"
                "        sMusicQueueData[s->track]->game_state = (gGameMode == eGameMode_Game);\n"
                "        sMusicQueueData[s->track]->music_enum = toParam[0];\n"
                "    }"
            )
            new_m_notify = (
                "    // psp_zmusic_override_default_queue: allow explicit eEventPlayMusic triggers\n"
                "    // to override pending default level music (situation 0) or restart silent tracks.\n"
                "    const S32 reqEnum = (S32)toParam[0];\n"
                "    const bool trackPlaying =\n"
                "        sMusicTrack[s->track].snd_id != 0 && xSndIDIsPlaying(sMusicTrack[s->track].snd_id);\n"
                "    const bool overridesDefault =\n"
                "        sMusicQueueData[s->track] != NULL && sMusicQueueData[s->track]->situation == 0;\n"
                "    const bool queueReady = (sMusicQueueData[s->track] == NULL) || overridesDefault;\n"
                "    const bool enumChanged = (reqEnum != sMusicLastEnum[s->track]) || !trackPlaying || overridesDefault;\n"
                "\n"
                "    if (enumChanged && queueReady &&\n"
                "        (s->countMax == 0 || s->count < s->countMax) && !(s->delay > s->elapsedTime))\n"
                "    {\n"
                "        if (reqEnum == sMusicLastEnum[s->track] && trackPlaying && overridesDefault)\n"
                "        {\n"
                "            sMusicQueueData[s->track] = NULL;\n"
                "            sMusicTimer[s->track] = 0.0f;\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            sMusicTimer[s->track] = s->punchDelay;\n"
                "            sMusicQueueData[s->track] = s;\n"
                "            sMusicQueueData[s->track]->game_state = (gGameMode == eGameMode_Game);\n"
                "            sMusicQueueData[s->track]->music_enum = toParam[0];\n"
                "        }\n"
                "    }"
            )
            old_m_kill = (
                "    for (S32 i = 0; i < 2; i++)\n"
                "    {\n"
                "        zMusicTrackInfo* track = &sMusicTrack[i];\n"
                "        if (track->snd_id != 0)\n"
                "        {\n"
                "            xSndStop(track->snd_id);\n"
                "            track->snd_id = 0;\n"
                "            track->loop = 0;\n"
                "            track->situation = NULL;\n"
                "        }\n"
                "    }"
            )
            new_m_kill = (
                "    for (S32 i = 0; i < 2; i++)\n"
                "    {\n"
                "        zMusicTrackInfo* track = &sMusicTrack[i];\n"
                "        if (track->snd_id != 0)\n"
                "        {\n"
                "            xSndStop(track->snd_id);\n"
                "            track->snd_id = 0;\n"
                "            track->loop = 0;\n"
                "            track->situation = NULL;\n"
                "        }\n"
                "        sMusicLastEnum[i] = -1;\n"
                "        sMusicQueueData[i] = NULL;\n"
                "        sMusicTimer[i] = 0.0f;\n"
                "    }"
            )
            if (txt_lf.count(old_m_decl) != 1 or txt_lf.count(old_m_init) != 1 or
                    txt_lf.count(old_m_case7) != 1 or txt_lf.count(old_m_notify) != 1 or
                    txt_lf.count(old_m_kill) != 1):
                raise ValueError("Expected zMusicInit/zMusicDo/zMusicNotifyEvent/zMusicKill anchors in zMusic.cpp")
            txt = (
                txt_lf.replace(old_m_decl, new_m_decl, 1)
                .replace(old_m_init, new_m_init, 1)
                .replace(old_m_case7, new_m_case7, 1)
                .replace(old_m_notify, new_m_notify, 1)
                .replace(old_m_kill, new_m_kill, 1)
            )
    elif rel_posix == "src/SB/Game/zNPCGoalVillager.cpp":
        # Mirror BilinearLerp[0] into active transition Blend slot so jaw keeps animating during anim transitions.
        txt = txt.replace(
            "        npc->model->Anim->Single->BilinearLerp[0] = xJaw_EvalData(jawdata, jawtime);",
            "        F32 jv = xJaw_EvalData(jawdata, jawtime);\n"
            "        npc->model->Anim->Single->BilinearLerp[0] = jv;\n"
            "        if (npc->model->Anim->Single->Blend) npc->model->Anim->Single->Blend->BilinearLerp[0] = jv;",
        )
    elif rel_posix == "src/SB/Game/zNPCTypeCommon.cpp":
        # CodeWarrior places xEnt at offset 0 of polymorphic zNPCCommon; GCC Itanium ABI
        # places vptr at offset 0 and shifts xEnt to +4. SndStart passes (xEnt*)owner to
        # xSndPlay3D, which strips the low 2 channel bits and calls xEntGetPos(). Using
        # (xEnt*)this aligns owner with the xEnt subobject so xEntGetPos() reads real model->Mat.
        txt = txt.replace(
            "owner = (U32)this + (flg_snd & 0x3);",
            "owner = (U32)(xEnt*)this + (flg_snd & 0x3);",
            1,
        )
        txt = txt.replace(
            "S32 owner = (S32)this;",
            "S32 owner = (S32)(xEnt*)this;",
        )
        txt = txt.replace(
            "return xSndIsPlaying(0, (U32)this + (flg_chan & 3));",
            "return xSndIsPlaying(0, (U32)(xEnt*)this + (flg_chan & 3));",
            1,
        )
        # Same GCC Itanium ABI vptr (+4B) adjustment for eEventSetUpdateDistance (27 retail links).
        for old_cb, new_cb in (
            (
                "xUpdateCull_SetCB(globals.updateMgr, npc, xUpdateCull_AlwaysTrueCB, NULL);",
                "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)npc, xUpdateCull_AlwaysTrueCB, NULL);",
            ),
            (
                "xUpdateCull_SetCB(globals.updateMgr, npc, xUpdateCull_DistanceSquaredCB, dist.v);",
                "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)npc, xUpdateCull_DistanceSquaredCB, dist.v);",
            ),
        ):
            if new_cb not in txt:
                if old_cb not in txt:
                    raise ValueError(f"Expected zNPCTypeCommon anchor: {old_cb}")
                txt = txt.replace(old_cb, new_cb, 1)
    elif rel_posix == "src/SB/Game/zNPCTypeBossPlankton.cpp":
        # Same GCC Itanium ABI vptr (+4B) adjustment so final boss B302 disables distance culling.
        old_bp_cb = "xUpdateCull_SetCB(globals.updateMgr, this, xUpdateCull_AlwaysTrueCB, NULL);"
        new_bp_cb = "xUpdateCull_SetCB(globals.updateMgr, (xEnt*)this, xUpdateCull_AlwaysTrueCB, NULL);"
        if new_bp_cb not in txt:
            if old_bp_cb not in txt:
                raise ValueError("Expected zNPCBPlankton xUpdateCull_SetCB anchor")
            txt = txt.replace(old_bp_cb, new_bp_cb, 1)
    elif rel_posix == "src/SB/Game/zNPCGoalRobo.cpp":
        # psyche->clt_owner is an xBase* pointing to the xBase subobject (+4 under GCC
        # Itanium ABI because zNPCCommon/xNPCBasic have a vptr at offset 0). Pointer-punning
        # *(T**)(&psyche->clt_owner) bypasses the static_cast -4 adjustment, shifting npc by +4
        # and crashing on FodBomb::Detonate() (RB01) and TubeAttack::MaryzFury().
        for old, new in (
            (
                "zNPCFodBomb* npc = *(zNPCFodBomb**)(&psyche->clt_owner);",
                "zNPCFodBomb* npc = (zNPCFodBomb*)(psyche->clt_owner);",
            ),
            (
                "zNPCTubelet* npc = *(zNPCTubelet**)(&psyche->clt_owner);",
                "zNPCTubelet* npc = (zNPCTubelet*)(psyche->clt_owner);",
            ),
        ):
            if old in txt:
                if txt.count(old) != 1:
                    raise ValueError(f"Expected one clt_owner punning site in {rel_posix}: {old}")
                txt = txt.replace(old, new, 1)
            elif new not in txt:
                raise ValueError(f"Expected clt_owner site in {rel_posix}: {new}")
    elif rel_posix == "src/SB/Core/x/xModel.h":
        txt = txt.replace(
            "const xVec3& to);\nvoid xModelSetMaterialAlpha(",
            "const xVec3& to);\n"
            "void xModelRender2D(const xModelInstance& model, const basic_rect<F32>& r,\n"
            "                    const xVec3& from, const xVec3& to, F32 width_scale);\n"
            "void xModelSetMaterialAlpha(", 1,
        )
    elif rel_posix == "src/SB/Core/x/xModel.cpp":
        # Place the model in the same normalized screen rectangle as 2D vertices.
        # GU uses its real projection window, which differs from the engine's 4:3 window.
        txt = txt.replace('#include "xModel.h"', '#include "xModel.h"\n#include "psp_ui_layout.h"', 1)
        # Ensure animated collision BSP refit epoch bumps on every refresh (including xEntDrive).
        old_coll_ref = "    m.Flags |= 0x1000;"
        new_coll_ref = (
            "    m.Flags |= 0x1000;\n"
            "    psp_rw_bump_anim_coll_epoch();"
        )
        if "psp_rw_bump_anim_coll_epoch();" not in txt:
            if old_coll_ref not in txt:
                raise ValueError("Expected xModelAnimCollRefresh flag anchor in xModel.cpp")
            txt = txt.replace(
                '#include "psp_ui_layout.h"',
                '#include "psp_ui_layout.h"\nextern "C" void psp_rw_bump_anim_coll_epoch(void);',
                1,
            )
            txt = txt.replace(old_coll_ref, new_coll_ref, 1)
        txt = txt.replace(
            "const xVec3& to)\n{",
            "const xVec3& to)\n"
            "{\n"
            "    xModelRender2D(model, r, from, to, 1.0f);\n"
            "}\n\n"
            "void xModelRender2D(const xModelInstance& model, const basic_rect<F32>& r,\n"
            "                    const xVec3& from, const xVec3& to, F32 width_scale)\n{", 1,
        )
        txt = txt.replace(
            "    F32 shearX = camvw->x * -(r.x * 2.0f + r.w - 1.0f);\n"
            "    F32 shearY = camvw->y * -(r.y * 2.0f + r.h - 1.0f);",
            "    F32 projection_x, projection_y;\n"
            "    psp_ui::projection_window(projection_x, projection_y);\n"
            "    F32 shearX = projection_x * -(r.x * 2.0f + r.w - 1.0f);\n"
            "    F32 shearY = projection_y * -(r.y * 2.0f + r.h - 1.0f);", 1,
        )
        txt = txt.replace(
            "void xModelRender2D(const xModelInstance& model, const basic_rect<F32>& r,\n"
            "                    const xVec3& from, const xVec3& to, F32 width_scale)\n{",
            "static inline void psp_mat4x3_mul_inline(xMat4x3* o, const xMat4x3* a, const xMat4x3* b)\n"
            "{\n"
            "    const F32 ax = a->pos.x, ay = a->pos.y, az = a->pos.z;\n"
            "    o->pos.x = ax * b->right.x + ay * b->up.x + az * b->at.x + b->pos.x;\n"
            "    o->pos.y = ax * b->right.y + ay * b->up.y + az * b->at.y + b->pos.y;\n"
            "    o->pos.z = ax * b->right.z + ay * b->up.z + az * b->at.z + b->pos.z;\n"
            "    const F32 rx = a->right.x, ry = a->right.y, rz = a->right.z;\n"
            "    o->right.x = rx * b->right.x + ry * b->up.x + rz * b->at.x;\n"
            "    o->right.y = rx * b->right.y + ry * b->up.y + rz * b->at.y;\n"
            "    o->right.z = rx * b->right.z + ry * b->up.z + rz * b->at.z;\n"
            "    const F32 ux = a->up.x, uy = a->up.y, uz = a->up.z;\n"
            "    o->up.x = ux * b->right.x + uy * b->up.x + uz * b->at.x;\n"
            "    o->up.y = ux * b->right.y + uy * b->up.y + uz * b->at.y;\n"
            "    o->up.z = ux * b->right.z + uy * b->up.z + uz * b->at.z;\n"
            "    const F32 tx = a->at.x, ty = a->at.y, tz = a->at.z;\n"
            "    o->at.x = tx * b->right.x + ty * b->up.x + tz * b->at.x;\n"
            "    o->at.y = tx * b->right.y + ty * b->up.y + tz * b->at.y;\n"
            "    o->at.z = tx * b->right.z + ty * b->up.z + tz * b->at.z;\n"
            "    o->flags = 0;\n"
            "}\n\n"
            "void xModelRender2D(const xModelInstance& model, const basic_rect<F32>& r,\n"
            "                    const xVec3& from, const xVec3& to, F32 width_scale)\n{", 1,
        )
        old_m2d = (
            "    xMat4x3 objmat, shearmat, temp1, temp2;\n"
            "    xMat3x3LookAt(&objmat, &to, &from);\n"
            "    xMat3x3Transpose(&objmat, &objmat);\n"
            "    objmat.pos.x = 0.0f;\n"
            "    objmat.pos.y = 0.0f;\n"
            "    objmat.pos.z = xVec3Dist(&to, &from);\n"
            "    objmat.flags = 0;\n\n"
            "    const RwV2d* camvw = RwCameraGetViewWindow(camera);\n"
            "    F32 viewscale = camvw->x * r.w * 2.0f;\n"
            "    F32 projection_x, projection_y;\n"
            "    psp_ui::projection_window(projection_x, projection_y);\n"
            "    F32 shearX = projection_x * -(r.x * 2.0f + r.w - 1.0f);\n"
            "    F32 shearY = projection_y * -(r.y * 2.0f + r.h - 1.0f);\n\n"
            "    shearmat.right.x = viewscale;\n"
            "    shearmat.right.y = 0.0f;\n"
            "    shearmat.right.z = 0.0f;\n"
            "    shearmat.up.x = 0.0f;\n"
            "    shearmat.up.y = viewscale;\n"
            "    shearmat.up.z = 0.0f;\n"
            "    shearmat.at.x = shearX;\n"
            "    shearmat.at.y = shearY;\n"
            "    shearmat.at.z = 1.0f;\n"
            "    shearmat.pos.x = 0.0f;\n"
            "    shearmat.pos.y = 0.0f;\n"
            "    shearmat.pos.z = 0.0f;\n"
            "    shearmat.flags = 0;\n\n"
            "    xMat4x3Mul(&temp1, &objmat, &shearmat);\n"
            "    xMat4x3Mul(&temp2, &temp1, (xMat4x3*)cammat);\n"
            "    xMat4x3Mul(&objmat, (xMat4x3*)model.Mat, &temp2);"
        )
        new_m2d = (
            "    xMat4x3 objmat, shearmat, temp1, temp2;\n"
            "    const RwV2d* camvw = RwCameraGetViewWindow(camera);\n"
            "    const F32 viewscale = camvw->x * r.w * 2.0f;\n"
            "    F32 projection_x, projection_y;\n"
            "    psp_ui::projection_window(projection_x, projection_y);\n"
            "    const F32 shearX = projection_x * -(r.x * 2.0f + r.w - 1.0f);\n"
            "    const F32 shearY = projection_y * -(r.y * 2.0f + r.h - 1.0f);\n"
            "    if (from.x == to.x && from.y == to.y && from.z != to.z)\n"
            "    {\n"
            "        // xMat3x3LookAt(&objmat, &to, &from) calls xMat3x3LookVec(from - to),\n"
            "        // which negates `at`: +Z gives diag(-1, +1, -1), -Z gives diag(+1, +1, +1).\n"
            "        const F32 s = (from.z > to.z) ? -1.0f : 1.0f;\n"
            "        const F32 dz = (from.z > to.z) ? (from.z - to.z) : (to.z - from.z);\n"
            "        const F32 vsx = viewscale * width_scale;\n"
            "        temp1.right.x = s * vsx; temp1.right.y = 0.0f; temp1.right.z = 0.0f;\n"
            "        temp1.up.x = 0.0f; temp1.up.y = viewscale; temp1.up.z = 0.0f;\n"
            "        temp1.at.x = s * shearX; temp1.at.y = s * shearY; temp1.at.z = s;\n"
            "        temp1.pos.x = dz * shearX; temp1.pos.y = dz * shearY; temp1.pos.z = dz;\n"
            "        temp1.flags = 0;\n"
            "        const xMat4x3* cm = (const xMat4x3*)cammat;\n"
            "        temp2.right.x = s * vsx * cm->right.x;\n"
            "        temp2.right.y = s * vsx * cm->right.y;\n"
            "        temp2.right.z = s * vsx * cm->right.z;\n"
            "        temp2.up.x = viewscale * cm->up.x;\n"
            "        temp2.up.y = viewscale * cm->up.y;\n"
            "        temp2.up.z = viewscale * cm->up.z;\n"
            "        temp2.at.x = s * (shearX * cm->right.x + shearY * cm->up.x + cm->at.x);\n"
            "        temp2.at.y = s * (shearX * cm->right.y + shearY * cm->up.y + cm->at.y);\n"
            "        temp2.at.z = s * (shearX * cm->right.z + shearY * cm->up.z + cm->at.z);\n"
            "        temp2.pos.x = (s * dz) * temp2.at.x + cm->pos.x;\n"
            "        temp2.pos.y = (s * dz) * temp2.at.y + cm->pos.y;\n"
            "        temp2.pos.z = (s * dz) * temp2.at.z + cm->pos.z;\n"
            "        temp2.flags = 0;\n"
            "        psp_mat4x3_mul_inline(&objmat, (const xMat4x3*)model.Mat, &temp2);\n"
            "    }\n"
            "    else\n"
            "    {\n"
            "        xMat3x3LookAt(&objmat, &to, &from);\n"
            "        xMat3x3Transpose(&objmat, &objmat);\n"
            "        objmat.pos.x = 0.0f;\n"
            "        objmat.pos.y = 0.0f;\n"
            "        objmat.pos.z = xVec3Dist(&to, &from);\n"
            "        objmat.flags = 0;\n"
            "        shearmat.right.x = viewscale * width_scale;\n"
            "        shearmat.right.y = 0.0f;\n"
            "        shearmat.right.z = 0.0f;\n"
            "        shearmat.up.x = 0.0f;\n"
            "        shearmat.up.y = viewscale;\n"
            "        shearmat.up.z = 0.0f;\n"
            "        shearmat.at.x = shearX;\n"
            "        shearmat.at.y = shearY;\n"
            "        shearmat.at.z = 1.0f;\n"
            "        shearmat.pos.x = 0.0f;\n"
            "        shearmat.pos.y = 0.0f;\n"
            "        shearmat.pos.z = 0.0f;\n"
            "        shearmat.flags = 0;\n"
            "        xMat4x3Mul(&temp1, &objmat, &shearmat);\n"
            "        xMat4x3Mul(&temp2, &temp1, (xMat4x3*)cammat);\n"
            "        psp_mat4x3_mul_inline(&objmat, (const xMat4x3*)model.Mat, &temp2);\n"
            "    }"
        )
        if old_m2d in txt:
            txt = txt.replace(old_m2d, new_m2d, 1)
        elif new_m2d not in txt:
            raise ValueError("Expected xModelRender2D body in xModel.cpp")
        txt = txt.replace(
            "    if (!iModelCull(modelInst->Data, modelInst->Mat))\n    {",
            "    if (!iModelCull(modelInst->Data, modelInst->Mat))\n    {\n"
            "        if (modelInst->Parent)\n"
            "        {\n"
            "            if (modelInst->Parent->Anim && modelInst->Parent->BoneCount > 1 &&\n"
            "                psp_port_consume_deferred_eval(modelInst->Parent))\n"
            "            {\n"
            "                xModelEvalSingle(modelInst->Parent);\n"
            "            }\n"
            "            if (psp_port_consume_deferred_eval(modelInst))\n"
            "            {\n"
            "                xModelEvalSingle(modelInst);\n"
            "            }\n"
            "        }\n"
            "        else if (modelInst->Anim && modelInst->BoneCount > 1 &&\n"
            "                 psp_port_consume_deferred_eval(modelInst))\n"
            "        {\n"
            "            xModelEvalSingle(modelInst);\n"
            "        }",
            1,
        ).replace(
            "    if (!iModelCull(modelInst->Data, modelInst->Mat))\r\n    {",
            "    if (!iModelCull(modelInst->Data, modelInst->Mat))\r\n    {\r\n"
            "        if (modelInst->Parent)\r\n"
            "        {\r\n"
            "            if (modelInst->Parent->Anim && modelInst->Parent->BoneCount > 1 &&\r\n"
            "                psp_port_consume_deferred_eval(modelInst->Parent))\r\n"
            "            {\r\n"
            "                xModelEvalSingle(modelInst->Parent);\r\n"
            "            }\r\n"
            "            if (psp_port_consume_deferred_eval(modelInst))\r\n"
            "            {\r\n"
            "                xModelEvalSingle(modelInst);\r\n"
            "            }\r\n"
            "        }\r\n"
            "        else if (modelInst->Anim && modelInst->BoneCount > 1 &&\r\n"
            "                 psp_port_consume_deferred_eval(modelInst))\r\n"
            "        {\r\n"
            "            xModelEvalSingle(modelInst);\r\n"
            "        }",
            1,
        )
        if "psp_detail_profile.h" not in txt:
            txt = txt.replace('#include "xModel.h"', '#include "xModel.h"\n#include "psp_detail_profile.h"\n#include "psp_model_render2d.h"', 1)
            txt = txt.replace(
                "    temp1 = *(xMat4x3*)model.Mat;\n    *model.Mat = *(RwMatrix*)&objmat;\n\n    iModelRender(model.Data, model.Mat);\n\n    *model.Mat = *(RwMatrix*)&temp1;",
                "    int psp_pre_cls = -1;\n"
                "    if (model.Data && model.Data->boundingSphere.radius >= 0.0f &&\n"
                "        r.x >= -0.25f && r.y >= -0.25f && (r.x + r.w) <= 1.25f && (r.y + r.h) <= 1.25f)\n"
                "    {\n"
                "        const RwMatrix* mm = model.Mat;\n"
                "        const F32 tzx = mm->right.x * temp1.right.z + mm->right.y * temp1.up.z + mm->right.z * temp1.at.z;\n"
                "        const F32 tzy = mm->up.x    * temp1.right.z + mm->up.y    * temp1.up.z + mm->up.z    * temp1.at.z;\n"
                "        const F32 tzz = mm->at.x    * temp1.right.z + mm->at.y    * temp1.up.z + mm->at.z    * temp1.at.z;\n"
                "        const F32 tzp = mm->pos.x   * temp1.right.z + mm->pos.y   * temp1.up.z + mm->pos.z   * temp1.at.z + temp1.pos.z;\n"
                "        const RwSphere& sph = model.Data->boundingSphere;\n"
                "        const F32 cz = sph.center.x * tzx + sph.center.y * tzy + sph.center.z * tzz + tzp;\n"
                "        const F32 rz = sph.radius * sqrtf(tzx * tzx + tzy * tzy + tzz * tzz) * 1.35f + 0.05f;\n"
                "        const F32 near_z = psp_gu_active_near_z();\n"
                "        if ((cz - rz) > near_z * 1.15f && (cz + rz) < 300.0f)\n"
                "        {\n"
                "            psp_pre_cls = 2;\n"
                "        }\n"
                "    }\n"
                "    temp1 = *(xMat4x3*)model.Mat;\n"
                "    *model.Mat = *(RwMatrix*)&objmat;\n\n"
                "    psp_dp_inc(PSP_DC_HUD_MOD2D);\n"
                "    psp_imodel_render_2d(model.Data, model.Mat, psp_pre_cls);\n\n"
                "    *model.Mat = *(RwMatrix*)&temp1;",
                1,
            )
            txt = txt.replace(
                "    if (!iModelCull(modelInst->Data, modelInst->Mat))\n    {",
                "    uint64_t dp_cull0 = g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL;\n"
                "    bool dp_vis = !iModelCull(modelInst->Data, modelInst->Mat);\n"
                "    if (dp_cull0) psp_dp_add_us(PSP_DP_BO_CULL, dp_cull0);\n"
                "    if (dp_vis)\n    {",
                1,
            )
            txt = txt.replace(
                "        if (modelInst->RedMultiplier != 1.0f || modelInst->GreenMultiplier != 1.0f ||\n"
                "            modelInst->BlueMultiplier != 1.0f)\n"
                "        {\n"
                "            xModelMaterialMul(modelInst, modelInst->RedMultiplier, modelInst->GreenMultiplier,\n"
                "                              modelInst->BlueMultiplier);\n"
                "        }\n"
                "\n"
                "        reset = TRUE;\n"
                "        xModelSetMaterialAlpha(modelInst, (U8)(modelInst->Alpha * 255.0f) & 0xFF);",
                "        uint64_t dp_mat0 = g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL;\n"
                "        bool psp_hw_inst_mod = false;\n"
                "        const bool psp_rgb_mod = (modelInst->RedMultiplier != 1.0f ||\n"
                "                                  modelInst->GreenMultiplier != 1.0f ||\n"
                "                                  modelInst->BlueMultiplier != 1.0f);\n"
                "        const U8 psp_alpha_u8 = (U8)(modelInst->Alpha * 255.0f) & 0xFF;\n"
                "        const bool psp_default_cb = (!modelInst->Data->renderCallBack ||\n"
                "                                     modelInst->Data->renderCallBack == AtomicDefaultRenderCallBack);\n"
                "        if (!(modelInst->Flags & 0x80) && psp_default_cb && !psp_imodel_mat_dirty())\n"
                "        {\n"
                "            if (!psp_rgb_mod && psp_alpha_u8 == 255 && psp_imodel_try_skip_opaque_mat(modelInst->Data))\n"
                "            {\n"
                "                reset = 0;\n"
                "            }\n"
                "            else\n"
                "            {\n"
                "                psp_gu_set_instance_mod(modelInst->RedMultiplier, modelInst->GreenMultiplier,\n"
                "                                        modelInst->BlueMultiplier, psp_alpha_u8,\n"
                "                                        psp_rgb_mod ? 1 : 0, 1);\n"
                "                psp_hw_inst_mod = true;\n"
                "                reset = 0;\n"
                "            }\n"
                "        }\n"
                "        else if (psp_rgb_mod)\n"
                "        {\n"
                "            xModelMaterialMul(modelInst, modelInst->RedMultiplier, modelInst->GreenMultiplier,\n"
                "                              modelInst->BlueMultiplier);\n"
                "            xModelSetMaterialAlpha(modelInst, psp_alpha_u8);\n"
                "            reset = (U8)psp_imodel_mat_dirty();\n"
                "        }\n"
                "        else if (modelInst->Alpha == 1.0f && psp_imodel_try_skip_opaque_mat(modelInst->Data))\n"
                "        {\n"
                "            reset = 0;\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            xModelSetMaterialAlpha(modelInst, psp_alpha_u8);\n"
                "            reset = (U8)psp_imodel_mat_dirty();\n"
                "        }\n"
                "        if (dp_mat0) psp_dp_add_us(PSP_DP_BO_MAT, dp_mat0);",
                1,
            )
            txt = txt.replace(
                "            iModelRender(modelInst->Data, modelInst->Mat);",
                "            PspDetailScope dp_ren(PSP_DP_BO_REN);\n"
                "            iModelRender(modelInst->Data, modelInst->Mat);\n"
                "            if (psp_hw_inst_mod) psp_gu_clear_instance_mod();",
                1,
            )
            txt = txt.replace(
                "    if (reset)\n    {\n        xModelResetMaterial(modelInst);\n    }",
                "    if (reset)\n    {\n"
                "        PspDetailScope dp_matr(PSP_DP_BO_MAT);\n"
                "        xModelResetMaterial(modelInst);\n"
                "    }",
                1,
            )
    elif rel_posix == "src/SB/Core/x/xHudUnitMeter.cpp":
        if "if (!widget::visible() || this->rc.a <= (0.5f / 255.0f))\n    {\n        return;\n    }\n    render_context unitrc" not in txt:
            old_um = "void xhud::unit_meter_widget::render()\n{\n    render_context unitrc = this->rc;"
            old_um_crlf = old_um.replace("\n", "\r\n")
            new_um = (
                "void xhud::unit_meter_widget::render()\n"
                "{\n"
                "    if (!widget::visible() || this->rc.a <= (0.5f / 255.0f))\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    render_context unitrc = this->rc;"
            )
            if old_um in txt:
                txt = txt.replace(old_um, new_um, 1)
            elif old_um_crlf in txt:
                txt = txt.replace(old_um_crlf, new_um.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected unit_meter_widget::render anchor in xHudUnitMeter.cpp")
    elif rel_posix == "src/SB/Core/x/xHudText.cpp":
        if "rc.a <= (0.5f / 255.0f)" not in txt and "void xhud::text_widget::render()" in txt:
            txt = txt.replace(
                "void xhud::text_widget::render()\n{\n    F32 boundX = tb.bounds.x;",
                "void xhud::text_widget::render()\n{\n    if (this->rc.a <= (0.5f / 255.0f))\n    {\n        return;\n    }\n    F32 boundX = tb.bounds.x;",
                1,
            )
        if "psp_hud_text_refresh_loc" not in txt:
            txt = txt.replace("\r\n", "\n")
            txt += (
                '\nextern "C" void psp_hud_text_refresh_loc(void* widget_ptr)\n{\n'
                "    if (!widget_ptr) return;\n"
                "    xhud::text_widget* w = (xhud::text_widget*)widget_ptr;\n"
                "    xhud::text_asset* asset = (xhud::text_asset*)w->a;\n"
                "    if (!asset || asset->text == 0) return;\n"
                "    xTextAsset* tasset = (xTextAsset*)xSTFindAsset(asset->text, NULL);\n"
                "    if (!tasset) return;\n"
                "    char* t = xTextAssetGetText(tasset);\n"
                "    U32 len = strlen(t);\n"
                "    if (len >= sizeof(w->text)) len = sizeof(w->text) - 1;\n"
                "    memcpy(w->text, t, len);\n"
                "    w->text[len] = '\\0';\n"
                "    w->tb.set_text(w->text);\n"
                "}\n"
            )
    elif rel_posix == "src/SB/Core/x/xHudModel.cpp":
        if "void model_widget::render()\n    {\n        if (!visible() || rc.a <= (0.5f / 255.0f))" not in txt:
            old_hm = "    void model_widget::render()\n    {\n        if (rc.a <= 0.0f)"
            old_hm_crlf = old_hm.replace("\n", "\r\n")
            new_hm = "    void model_widget::render()\n    {\n        if (!visible() || rc.a <= (0.5f / 255.0f))"
            if old_hm in txt:
                txt = txt.replace(old_hm, new_hm, 1)
            elif old_hm_crlf in txt:
                txt = txt.replace(old_hm_crlf, new_hm.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected model_widget::render anchor in xHudModel.cpp")
    elif rel_posix == "src/SB/Core/x/xHud.cpp":
        if "psp_model_render2d.h" not in txt and "render_one_model" in txt:
            txt = txt.replace("\r\n", "\n")
            txt = txt.replace('#include "xHud.h"', '#include "xHud.h"\n#include "psp_model_render2d.h"', 1)
            txt = txt.replace(
                "            xModelSetMaterialAlpha(&model, 255.0f * alpha + 0.5f);\n"
                "            xModelSetFrame(&model, &frame);\n"
                "            xModelRender2D(model, rect, from, to);",
                "            if (!psp_imodel_has_tex_override())\n"
                "            {\n"
                "                const U8 psp_hud_a = (U8)(255.0f * alpha + 0.5f);\n"
                "                if (psp_hud_a < 255)\n"
                "                {\n"
                "                    psp_gu_set_instance_mod(1.0f, 1.0f, 1.0f, psp_hud_a, 0, 1);\n"
                "                    xModelSetFrame(&model, &frame);\n"
                "                    xModelRender2D(model, rect, from, to);\n"
                "                    psp_gu_clear_instance_mod();\n"
                "                }\n"
                "                else\n"
                "                {\n"
                "                    xModelSetFrame(&model, &frame);\n"
                "                    xModelRender2D(model, rect, from, to);\n"
                "                }\n"
                "            }\n"
                "            else\n"
                "            {\n"
                "                xModelSetMaterialAlpha(&model, 255.0f * alpha + 0.5f);\n"
                "                xModelSetFrame(&model, &frame);\n"
                "                xModelRender2D(model, rect, from, to);\n"
                "            }",
                1,
            )
            txt = txt.replace(
                "    void widget::render_all()\n"
                "    {\n"
                "        debug_render();\n"
                "        for (U32 i = 0; i < lengthof(known_types); ++i)\n"
                "        {\n"
                "            for_each(known_types[i].widget_type, known_types[i].widget_size, fp_render);\n"
                "        }\n"
                "    }",
                "    extern void psp_hud_font_meter_batch_begin();\n"
                "    extern void psp_hud_font_meter_batch_end();\n\n"
                "    void widget::render_all()\n"
                "    {\n"
                "        debug_render();\n"
                "        for (U32 i = 0; i < lengthof(known_types); ++i)\n"
                "        {\n"
                "            const bool is_fm = (known_types[i].widget_type == eBaseTypeHUD_font_meter);\n"
                "            if (is_fm) psp_hud_font_meter_batch_begin();\n"
                "            for_each(known_types[i].widget_type, known_types[i].widget_size, fp_render);\n"
                "            if (is_fm) psp_hud_font_meter_batch_end();\n"
                "        }\n"
                "    }",
                1,
            )
        if "render_one_model" in txt and "if (rc.rot.y == 0.0f && rc.rot.z == 0.0f)" not in txt:
            txt = txt.replace(
                "        xMat4x3 frame;\n"
                "        xMat3x3Euler(&frame, rc.rot.x, rc.rot.y, rc.rot.z);\n"
                "        frame.right *= (1.0f + rc.loc.z);\n"
                "        frame.up *= (1.0f + rc.loc.z);\n"
                "        frame.at *= 0.0099999998f;",
                "        xMat4x3 frame;\n"
                "        const F32 s = 1.0f + rc.loc.z;\n"
                "        if (rc.rot.y == 0.0f && rc.rot.z == 0.0f)\n"
                "        {\n"
                "            if (rc.rot.x == 0.0f)\n"
                "            {\n"
                "                frame.right.x = s; frame.right.y = 0.0f; frame.right.z = 0.0f;\n"
                "                frame.up.x = 0.0f; frame.up.y = s; frame.up.z = 0.0f;\n"
                "                frame.at.x = 0.0f; frame.at.y = 0.0f; frame.at.z = 0.0099999998f;\n"
                "                frame.flags = 0;\n"
                "            }\n"
                "            else\n"
                "            {\n"
                "                const F32 isy = isin(rc.rot.x);\n"
                "                const F32 icy = icos(rc.rot.x);\n"
                "                frame.right.x = icy * s; frame.right.y = 0.0f; frame.right.z = -isy * s;\n"
                "                frame.up.x = 0.0f; frame.up.y = s; frame.up.z = 0.0f;\n"
                "                frame.at.x = isy * 0.0099999998f; frame.at.y = 0.0f; frame.at.z = icy * 0.0099999998f;\n"
                "                frame.flags = 0;\n"
                "            }\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            xMat3x3Euler(&frame, rc.rot.x, rc.rot.y, rc.rot.z);\n"
                "            frame.right *= s;\n"
                "            frame.up *= s;\n"
                "            frame.at *= 0.0099999998f;\n"
                "        }",
                1,
            )
    elif rel_posix == "src/SB/Core/x/xHudFontMeter.cpp":
        txt = txt.replace('#include "xHudFontMeter.h"',
                          '#include "xHudFontMeter.h"\n#include "psp_ui_layout.h"', 1)
        if "this->xf.start_render();" not in txt and "void xhud::font_meter_widget::render()" in txt:
            txt = txt.replace(
                "void xhud::font_meter_widget::render()\n\n{\n"
                "    F32 x = this->offset.x + this->rc.loc.x;\n"
                "    F32 y = this->offset.y + this->rc.loc.y;\n"
                "    if (this->font.drop_c.a > 0)\n"
                "    {\n"
                "        this->xf.color = this->font.drop_c;\n"
                "        this->xf.render(this->buffer, x + this->font.drop_x, y + this->font.drop_y);\n"
                "    }\n"
                "    if (this->font.c.a > 0)\n"
                "    {\n"
                "        this->xf.color = this->font.c;\n"
                "        this->xf.render(this->buffer, x, y);\n"
                "    }\n"
                "}",
                "static bool s_psp_fm_batch_depth = false;\n"
                "static S32 s_psp_fm_batch_font_id = -1;\n"
                "static xfont s_psp_fm_batch_xf;\n"
                "namespace xhud {\n"
                "void psp_hud_font_meter_batch_begin() { s_psp_fm_batch_depth = true; s_psp_fm_batch_font_id = -1; }\n"
                "void psp_hud_font_meter_batch_end()\n"
                "{\n"
                "    if (s_psp_fm_batch_font_id >= 0) { s_psp_fm_batch_xf.stop_render(); s_psp_fm_batch_font_id = -1; }\n"
                "    s_psp_fm_batch_depth = false;\n"
                "}\n"
                "}\n\n"
                "void xhud::font_meter_widget::render()\n{\n"
                "    if (!widget::visible() || this->rc.a <= (0.5f / 255.0f))\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    const bool draw_drop = this->font.drop_c.a > 0;\n"
                "    const bool draw_main = this->font.c.a > 0;\n"
                "    if (!draw_drop && !draw_main)\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    F32 x = this->offset.x + this->rc.loc.x;\n"
                "    F32 y = this->offset.y + this->rc.loc.y;\n"
                "    if (s_psp_fm_batch_depth)\n"
                "    {\n"
                "        if (s_psp_fm_batch_font_id != (S32)this->xf.id)\n"
                "        {\n"
                "            if (s_psp_fm_batch_font_id >= 0) s_psp_fm_batch_xf.stop_render();\n"
                "            this->xf.start_render();\n"
                "            s_psp_fm_batch_xf = this->xf;\n"
                "            s_psp_fm_batch_font_id = (S32)this->xf.id;\n"
                "        }\n"
                "    }\n"
                "    else\n"
                "    {\n"
                "        this->xf.start_render();\n"
                "    }\n"
                "    if (draw_drop)\n"
                "    {\n"
                "        this->xf.color = this->font.drop_c;\n"
                "        this->xf.irender(this->buffer, x + this->font.drop_x, y + this->font.drop_y);\n"
                "    }\n"
                "    if (draw_main)\n"
                "    {\n"
                "        this->xf.color = this->font.c;\n"
                "        this->xf.irender(this->buffer, x, y);\n"
                "    }\n"
                "    if (!s_psp_fm_batch_depth)\n"
                "    {\n"
                "        this->xf.stop_render();\n"
                "    }\n"
                "}",
                1,
            )
        txt = txt.replace("this->xf.space = this->font.space;",
                          "this->xf.space = this->font.space * psp_ui::uniform_scale_x;")
        txt = txt.replace("this->xf.width = this->font.w;",
                          "this->xf.width = this->font.w * psp_ui::uniform_scale_x;", 1)
        txt = txt.replace("this->xf.width = a;", "this->xf.width = a * psp_ui::uniform_scale_x;", 1)
    elif rel_posix == "src/SB/Core/x/xFont.cpp":
        if '#include "psp_localization.h"' not in txt:
            txt = txt.replace('#include "xFont.h"', '#include "xFont.h"\n#include "psp_localization.h"', 1)
        if "#define TL_CACHE_COUNT 1" in txt:
            txt = txt.replace("#define TL_CACHE_COUNT 1", "#define TL_CACHE_COUNT 6", 1)
        # Fix retail typo (RwRenderStateSet instead of Get for ZTESTENABLE).
        # Do NOT elide RwRenderStateSet calls here: 3D draws and RwCameraBeginUpdate
        # mutate GU state directly, so rw_gu.cpp deduplicates against real GE caches.
        txt = txt.replace(
            "    RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void*)&oldrs.ztestenable); // RwRenderStateSet lol",
            "    RwRenderStateGet(rwRENDERSTATEZTESTENABLE, (void*)&oldrs.ztestenable);",
            1,
        )
        # Expand font glyph tables from 127 to 255 so full Latin + CP1251 Cyrillic coexist cleanly.
        txt = txt.replace("        U8 char_set[128]; // 0x14", "        U8 char_set[256]; // 0x14", 1)
        txt = txt.replace("        } char_pos[127]; // 0x94", "        } char_pos[255]; // 0x94", 1)
        txt = txt.replace("        basic_rect<F32> tex_bounds[127];", "        basic_rect<F32> tex_bounds[255];", 1)
        txt = txt.replace("        basic_rect<F32> bounds[127];", "        basic_rect<F32> bounds[255];", 1)
        txt = txt.replace("        xVec2 dstfrac[127];", "        xVec2 dstfrac[255];", 1)
        # Map lowercase CP1251 Cyrillic -> uppercase for uppercase-only fonts (font1_sb, flag 0x1).
        old_case_map = (
            "            if ((a.flags & 0x1) && c >= 'A' && c <= 'Z')\n"
            "            {\n"
            "                fd.char_index[c + 0x20] = i;\n"
            "            }\n"
            "            else if ((a.flags & 0x2) && c >= 'a' && c <= 'z')\n"
            "            {\n"
            "                fd.char_index[c - 0x20] = i;\n"
            "            }"
        )
        new_case_map = (
            "            if ((a.flags & 0x1) && c >= 'A' && c <= 'Z')\n"
            "            {\n"
            "                fd.char_index[c + 0x20] = i;\n"
            "            }\n"
            "            else if ((a.flags & 0x1) && (U8)c >= 0xC0u && (U8)c <= 0xDFu)\n"
            "            {\n"
            "                fd.char_index[(U8)c + 0x20u] = i;\n"
            "            }\n"
            "            else if ((a.flags & 0x1) && (U8)c == 0xA8u)\n"
            "            {\n"
            "                fd.char_index[0xB8u] = i;\n"
            "            }\n"
            "            else if ((a.flags & 0x2) && c >= 'a' && c <= 'z')\n"
            "            {\n"
            "                fd.char_index[c - 0x20] = i;\n"
            "            }\n"
            "            else if ((a.flags & 0x2) && (U8)c >= 0xE0u)\n"
            "            {\n"
            "                fd.char_index[(U8)c - 0x20u] = i;\n"
            "            }\n"
            "            else if ((a.flags & 0x2) && (U8)c == 0xB8u)\n"
            "            {\n"
            "                fd.char_index[0xA8u] = i;\n"
            "            }"
        )
        txt = txt.replace(old_case_map, new_case_map, 1)
        # Apply optional Cyrillic font atlas overrides from ru_loc.bin before reset_font_spacing().
        old_font_lookup = "        xSTFindAsset(default_font_assets[i].tex_id, NULL);"
        new_font_lookup = (
            "        void* psp_font_tex = xSTFindAsset(default_font_assets[i].tex_id, NULL);\n"
            "        if (i <= 1 && psp_font_tex && psp_loc_apply_font_texture(default_font_assets[i].tex_id, psp_font_tex))\n"
            "        {\n"
            "            size_t base_len = 0;\n"
            "            while (base_len < 255u && default_font_assets[i].char_set[base_len] != 0u) ++base_len;\n"
            "            size_t added = (i == 0)\n"
            "                ? psp_loc_font1_extra_charset(&default_font_assets[i].char_set[base_len], 255u - base_len)\n"
            "                : psp_loc_font_sb_extra_charset(&default_font_assets[i].char_set[base_len], 255u - base_len);\n"
            "            default_font_assets[i].char_set[base_len + added] = 0u;\n"
            "        }"
        )
        txt = txt.replace(old_font_lookup, new_font_lookup, 1)
    elif rel_posix == "src/SB/Game/zHud.cpp":
        txt = txt.replace('#include "zHud.h"', '#include "zHud.h"\n#include "psp_ui_layout.h"', 1)
        txt = txt.replace(
            "        if (!last_paused && zGameIsPaused())",
            "        const bool showing_pause_inventory = psp_ui::pause_shows_inventory();\n"
            "        if (!last_paused && showing_pause_inventory)", 1,
        )
        txt = txt.replace("else if (last_paused && !zGameIsPaused())",
                          "else if (last_paused && !showing_pause_inventory)", 1)
        txt = txt.replace(
            "        xhud::render();",
            "        if (gGameMode == eGameMode_Game || gGameMode == eGameMode_Stall ||\n"
            "            psp_ui::pause_shows_inventory())\n"
            "        {\n"
            "            xhud::render();\n"
            "        }", 1,
        )
    elif rel_posix == "src/SB/Game/zUIFont.cpp":
        txt = txt.replace('#include "zUIFont.h"', '#include "zUIFont.h"\n#include "psp_ui_layout.h"', 1)
        txt = txt.replace(
            "    uif.text = NULL;",
            "    uif.text = NULL;\n    uif.text_id = id;",
            1,
        )
        txt = txt.replace("tb.font.width = NSCREENX(a.cdim[0]);",
                          "tb.font.width = NSCREENX(a.cdim[0]) * psp_ui::uniform_scale_x;", 1)
        txt = txt.replace("tb.font.space = NSCREENX(a.space[0]) - tb.font.width;",
                          "tb.font.space = NSCREENX(a.space[0]) * psp_ui::uniform_scale_x - tb.font.width;", 1)
    elif rel_posix == "src/SB/Core/x/xModelBucket.cpp":
        # Guard against unbucketed dynamic models when xModelBucketEnabled is active.
        if "if (!minst->Bucket)" not in txt:
            txt = txt.replace(
                "    xModelBucket* bucket;",
                "    if (!minst->Bucket)\n    {\n        xModelRenderSingle(minst);\n        return;\n    }\n    xModelBucket* bucket;",
                1,
            )
        # Keep the GC/PS2 alpha Z-prepass (iDrawSetFBMSK(0xFFFFFFFF) / iDrawSetFBMSK(0))
        # intact for (curPipeFlags & 0xC) == 0x8: psp_gu_set_fbmsk() now issues real
        # sceGuPixelMask(), and across all archives only 5 additive double-sided models
        # (dutchman_notsubboss_bind, dutchman_bind, bc02_tubes, waterpipe_bc,
        # cruise_bubble_bind) use this flag to prevent internal self-overdraw blow-out.
        # Skip invisible faded-out alpha models (< 4/255 alpha on RGB5650) before sorting/rendering.
        if "if (alphaFade <= 0.015f)" not in txt and "if (alphaFade <= 0.0f)" in txt:
            txt = txt.replace("if (alphaFade <= 0.0f)", "if (alphaFade <= 0.015f)", 1)
        if "minst->Alpha * alphaFade <= 0.015f" not in txt and "if ((minst->PipeFlags & 0xFF00) || alphaFade != 1.0f || minst->Alpha != 1.0f)" in txt:
            txt = txt.replace(
                "    if ((minst->PipeFlags & 0xFF00) || alphaFade != 1.0f || minst->Alpha != 1.0f)\n    {",
                "    if ((minst->PipeFlags & 0xFF00) || alphaFade != 1.0f || minst->Alpha != 1.0f)\n    {\n"
                "        if (((minst->PipeFlags >> 8) & 0xF) != 2 && (minst->Alpha * alphaFade <= 0.015f) &&\n"
                "            (!model->renderCallBack || model->renderCallBack == AtomicDefaultRenderCallBack) &&\n"
                "            (!bucket->Data || !bucket->Data->renderCallBack || bucket->Data->renderCallBack == AtomicDefaultRenderCallBack))\n"
                "            return;",
                1,
            )
        # Coalesce per-instance CULLBACK/CULLNONE ping-pong across xModelBucket_RenderOpaque.
        if "void xModelBucket_RenderOpaque()" in txt and "S32 psp_cull_back = 0;" not in txt:
            old_opaque_head = "    xModelBucketEnabled = 0;\n\n    for (S32 i = 0; i < sBucketCount; i++)"
            new_opaque_head = "    xModelBucketEnabled = 0;\n    S32 psp_cull_back = 0;\n\n    for (S32 i = 0; i < sBucketCount; i++)"
            old_cull_pre = (
                "            if ((minst->PipeFlags & 0x30) == 0x20)\n"
                "            {\n"
                "                RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);\n"
                "            }"
            )
            new_cull_pre = (
                "            const S32 want_cull_back = ((minst->PipeFlags & 0x30) == 0x20) ? 1 : 0;\n"
                "            if (want_cull_back != psp_cull_back)\n"
                "            {\n"
                "                RwRenderStateSet(rwRENDERSTATECULLMODE,\n"
                "                                 (void*)(want_cull_back ? rwCULLMODECULLBACK : rwCULLMODECULLNONE));\n"
                "                psp_cull_back = want_cull_back;\n"
                "            }"
            )
            old_cull_post = (
                "            if ((minst->PipeFlags & 0x30) == 0x20)\n"
                "            {\n"
                "                RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLNONE);\n"
                "            }"
            )
            old_opaque_tail = (
                "        bucket->List = NULL;\n"
                "    }\n"
                "}"
            )
            new_opaque_tail = (
                "        bucket->List = NULL;\n"
                "    }\n"
                "    if (psp_cull_back)\n"
                "    {\n"
                "        RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLNONE);\n"
                "    }\n"
                "}"
            )
            txt = txt.replace("\r\n", "\n")
            if txt.count(old_opaque_head) == 1 and txt.count(old_cull_pre) == 1 and txt.count(old_cull_post) == 1 and txt.count(old_opaque_tail) == 1:
                txt = txt.replace(old_opaque_head, new_opaque_head, 1)
                txt = txt.replace(old_cull_pre, new_cull_pre, 1)
                txt = txt.replace(old_cull_post, "", 1)
                txt = txt.replace(old_opaque_tail, new_opaque_tail, 1)
            else:
                raise ValueError("Expected exact xModelBucket_RenderOpaque cull-coalescing anchors")
        if "psp_gu_is_draw_distance_active" not in txt and "xglobals->fog.type = oldfogtype;" in txt:
            txt_lf = txt.replace("\r\n", "\n")
            old_fog_disable = (
                "            if (xorPipeFlags & 0x10000)\n"
                "            {\n"
                "                if (curPipeFlags & 0x10000)\n"
                "                {\n"
                "                    xglobals->fog.type = rwFOGTYPENAFOGTYPE;\n"
                "                    iCameraSetFogRenderStates();\n"
                "                }\n"
                "                else\n"
                "                {\n"
                "                    xglobals->fog.type = oldfogtype;\n"
                "                    iCameraSetFogRenderStates();\n"
                "                }\n"
                "            }"
            )
            new_fog_disable = (
                "            if (xorPipeFlags & 0x10000)\n"
                "            {\n"
                "                if (curPipeFlags & 0x10000)\n"
                "                {\n"
                "                    if (!(((curPipeFlags >> 12) & 0xF) == 2 && psp_gu_is_draw_distance_active()))\n"
                "                    {\n"
                "                        xglobals->fog.type = rwFOGTYPENAFOGTYPE;\n"
                "                        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)FALSE);\n"
                "                    }\n"
                "                }\n"
                "                else\n"
                "                {\n"
                "                    xglobals->fog.type = oldfogtype;\n"
                "                    if (oldfogtype != rwFOGTYPENAFOGTYPE ||\n"
                "                        (oldfogtype == rwFOGTYPENAFOGTYPE && psp_gu_is_draw_distance_active()))\n"
                "                    {\n"
                "                        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)TRUE);\n"
                "                    }\n"
                "                }\n"
                "            }"
            )
            old_fog_tail = (
                "        if (lastPipeFlags & 0x10000)\n"
                "        {\n"
                "            xglobals->fog.type = oldfogtype;\n"
                "            iCameraSetFogRenderStates();\n"
                "        }"
            )
            new_fog_tail = (
                "        if (lastPipeFlags & 0x10000)\n"
                "        {\n"
                "            xglobals->fog.type = oldfogtype;\n"
                "            if (oldfogtype != rwFOGTYPENAFOGTYPE ||\n"
                "                (oldfogtype == rwFOGTYPENAFOGTYPE && psp_gu_is_draw_distance_active()))\n"
                "            {\n"
                "                RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)TRUE);\n"
                "            }\n"
                "        }"
            )
            if txt_lf.count(old_fog_disable) != 1 or txt_lf.count(old_fog_tail) != 1:
                raise ValueError("Expected xModelBucket.cpp DrawDistance fog restore anchors")
            txt = txt_lf.replace(old_fog_disable, new_fog_disable, 1).replace(old_fog_tail, new_fog_tail, 1)
        if "psp_detail_profile.h" not in txt and "void xModelBucket_RenderOpaque()" in txt:
            txt = txt.replace(
                '#include "xModelBucket.h"',
                '#include "xModelBucket.h"\n#include "zSurface.h"\n#include "psp_detail_profile.h"\n#include "psp_model_render2d.h"\n'
                'extern void xModelEvalSingle(xModelInstance* modelInst);\n'
                'static inline bool psp_surf_has_visual_fx(const xSurface* surf)\n'
                '{\n'
                '    if (!surf || !surf->moprops) return false;\n'
                '    const zSurfaceProps* pp = (const zSurfaceProps*)surf->moprops;\n'
                '    return ((pp->texanim_flags | pp->uvfx_flags) & 0x3u) != 0u;\n'
                '}\n'
                'static inline void psp_bucket_eval_deferred(xModelInstance* minst)\n'
                '{\n'
                '    if (minst->Parent)\n'
                '    {\n'
                '        if (minst->Parent->Anim && minst->Parent->BoneCount > 1 &&\n'
                '            psp_port_consume_deferred_eval(minst->Parent))\n'
                '        {\n'
                '            xModelEvalSingle(minst->Parent);\n'
                '        }\n'
                '        if (psp_port_consume_deferred_eval(minst))\n'
                '        {\n'
                '            xModelEvalSingle(minst);\n'
                '        }\n'
                '    }\n'
                '    else if (minst->Anim && minst->BoneCount > 1 &&\n'
                '             psp_port_consume_deferred_eval(minst))\n'
                '    {\n'
                '        xModelEvalSingle(minst);\n'
                '    }\n'
                '}',
                1,
            )
            txt = txt.replace(
                "        xModelBucket* bucket = &sBucketList[i];\n"
                "        RpAtomic* data = bucket->Data;\n"
                "        xModelInstance* minst = bucket->List;\n"
                "        while (minst)\n        {\n            xLightKit_Enable(minst->LightKit, xglobals->currWorld);",
                "        xModelBucket* bucket = &sBucketList[i];\n"
                "        xModelInstance* minst = bucket->List;\n"
                "        if (!minst) continue;\n"
                "        RpAtomic* data = bucket->Data;\n"
                "        const bool psp_bkt_default_cb = (data != NULL) &&\n"
                "            (!data->renderCallBack || data->renderCallBack == AtomicDefaultRenderCallBack);\n"
                "        const bool psp_bkt_opaque_mat = psp_bkt_default_cb && !psp_imodel_has_tex_override() &&\n"
                "            psp_imodel_try_skip_opaque_mat(data);\n"
                "        while (minst)\n        {\n"
                "            psp_dp_inc(PSP_DC_BO_MODELS);\n"
                "            if (minst->LightKit != gLastLightKit)\n"
                "            {\n"
                "                psp_dp_inc(PSP_DC_BO_LK_SW);\n"
                "                PspDetailScope dp_lk(PSP_DP_BO_LK);\n"
                "                xLightKit_Enable(minst->LightKit, xglobals->currWorld);\n"
                "            }",
                1,
            )
            txt = txt.replace(
                "        xLightKit_Enable(minst->LightKit, xglobals->currWorld);\n\n        oldHack = iModelHack_DisablePrelight;",
                "        if (minst->LightKit != gLastLightKit)\n"
                "        {\n"
                "            xLightKit_Enable(minst->LightKit, xglobals->currWorld);\n"
                "        }\n\n"
                "        oldHack = iModelHack_DisablePrelight;",
                1,
            )
            txt = txt.replace(
                "static xModelAlphaBucket* sAlphaList;",
                "static xModelAlphaBucket* sAlphaList;\nstatic RwSphere* sPspAlphaSpheres;\nstatic S32 sPspAlphaSphereCap;",
                1,
            )
            txt = txt.replace(
                "    sAlphaCount = 0;\n    sAlphaList = NULL;",
                "    sAlphaCount = 0;\n    sAlphaList = NULL;\n    sPspAlphaSpheres = NULL;\n    sPspAlphaSphereCap = 0;",
                1,
            )
            txt = txt.replace(
                "    sAlphaList =\n        (xModelAlphaBucket*)xMemAlloc(gActiveHeap, sAlphaCount * sizeof(xModelAlphaBucket), 0);",
                "    sAlphaList =\n        (xModelAlphaBucket*)xMemAlloc(gActiveHeap, sAlphaCount * sizeof(xModelAlphaBucket), 0);\n"
                "    sPspAlphaSphereCap = (sAlphaCount > 512) ? 512 : sAlphaCount;\n"
                "    sPspAlphaSpheres = (sPspAlphaSphereCap > 0)\n"
                "        ? (RwSphere*)xMemAlloc(gActiveHeap, sPspAlphaSphereCap * sizeof(RwSphere), 0)\n"
                "        : NULL;",
                1,
            )
            txt = txt.replace(
                "            sAlphaList[sAlphaCurr].Layer = (minst->PipeFlags >> 19) & 0x1F;\n"
                "            sAlphaCurr++;",
                "            const U32 psp_orig_layer = (minst->PipeFlags >> 19) & 0x1Fu;\n"
                "            const U32 psp_pf = minst->PipeFlags;\n"
                "            const bool psp_add_zno = (((psp_pf >> 12) & 0xFu) == 2u) &&\n"
                "                                     ((psp_pf & 0xCu) == 0x4u) &&\n"
                "                                     ((psp_pf & 0x30u) != 0x30u) &&\n"
                "                                     !psp_surf_has_visual_fx(minst->Surf);\n"
                "            U32 psp_bkey = 0u;\n"
                "            if (psp_add_zno)\n"
                "            {\n"
                "                const uintptr_t psp_dp = (uintptr_t)bucket->Data;\n"
                "                const U32 psp_h = ((U32)(psp_dp >> 4) ^ ((U32)(psp_dp >> 15) * 2654435761u) ^ (psp_pf * 40503u));\n"
                "                psp_bkey = (psp_h & 0xFFFu);\n"
                "            }\n"
                "            U32 psp_sph_slot = 0u;\n"
                "            U32 psp_cls_enc = 0u;\n"
                "            const int psp_cls = psp_imodel_last_cull_pre_cls();\n"
                "            if (sPspAlphaSpheres && sAlphaCurr < sPspAlphaSphereCap && psp_cls >= 0)\n"
                "            {\n"
                "                sPspAlphaSpheres[sAlphaCurr] = model->worldBoundingSphere;\n"
                "                psp_sph_slot = (U32)sAlphaCurr & 0x1FFu;\n"
                "                psp_cls_enc = (U32)(psp_cls + 1);\n"
                "            }\n"
                "            sAlphaList[sAlphaCurr].Layer = (psp_orig_layer << 24) |\n"
                "                                           (psp_add_zno ? (1u << 23) : 0u) |\n"
                "                                           (psp_bkey << 11) |\n"
                "                                           (psp_sph_slot << 2) |\n"
                "                                           psp_cls_enc;\n"
                "            sAlphaCurr++;",
                1,
            )
            txt = txt.replace(
                "    if (sAlphaCurr)\n    {\n        qsort(sAlphaList, sAlphaCurr, sizeof(xModelAlphaBucket), CmpAlphaBucket);\n    }",
                "    if (sAlphaCurr > 1)\n"
                "    {\n"
                "        if (sAlphaCurr <= 128)\n"
                "        {\n"
                "            for (S32 ai = 1; ai < sAlphaCurr; ai++)\n"
                "            {\n"
                "                xModelAlphaBucket key = sAlphaList[ai];\n"
                "                const U32 key_ord = key.Layer & 0xFFFFF800u;\n"
                "                S32 aj = ai - 1;\n"
                "                while (aj >= 0)\n"
                "                {\n"
                "                    const U32 cur_ord = sAlphaList[aj].Layer & 0xFFFFF800u;\n"
                "                    if (cur_ord > key_ord || (cur_ord == key_ord && sAlphaList[aj].SortValue < key.SortValue))\n"
                "                    {\n"
                "                        sAlphaList[aj + 1] = sAlphaList[aj];\n"
                "                        aj--;\n"
                "                    }\n"
                "                    else break;\n"
                "                }\n"
                "                sAlphaList[aj + 1] = key;\n"
                "            }\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            static const S32 kGaps[6] = { 132, 57, 23, 10, 4, 1 };\n"
                "            for (S32 gi = 0; gi < 6; gi++)\n"
                "            {\n"
                "                const S32 gap = kGaps[gi];\n"
                "                for (S32 ai = gap; ai < sAlphaCurr; ai++)\n"
                "                {\n"
                "                    xModelAlphaBucket key = sAlphaList[ai];\n"
                "                    const U32 key_ord = key.Layer & 0xFFFFF800u;\n"
                "                    S32 aj = ai - gap;\n"
                "                    while (aj >= 0)\n"
                "                    {\n"
                "                        const U32 cur_ord = sAlphaList[aj].Layer & 0xFFFFF800u;\n"
                "                        if (cur_ord > key_ord || (cur_ord == key_ord && sAlphaList[aj].SortValue < key.SortValue))\n"
                "                        {\n"
                "                            sAlphaList[aj + gap] = sAlphaList[aj];\n"
                "                            aj -= gap;\n"
                "                        }\n"
                "                        else break;\n"
                "                    }\n"
                "                    sAlphaList[aj + gap] = key;\n"
                "                }\n"
                "            }\n"
                "        }\n"
                "    }",
                1,
            )
        if "psp_imodel_expect_bucket_orig" not in txt and "void xModelBucket_RenderOpaque()" in txt:
            txt = txt.replace(
                "void xModelBucket_RenderAlphaLayer(S32 maxLayer)\n{",
                "__attribute__((noinline)) void xModelBucket_RenderAlphaLayer(S32 maxLayer)\n{",
                1,
            )
            txt = txt.replace(
                "            if (minst->Surf)\n            {\n                xEntSetupPipeline(minst->Surf, data);\n            }",
                "            const bool psp_surf_fx = psp_surf_has_visual_fx(minst->Surf);\n"
                "            if (psp_surf_fx)\n            {\n                xEntSetupPipeline(minst->Surf, data);\n            }",
                1,
            )
            txt = txt.replace(
                "            if (minst->Surf)\n            {\n                xEntRestorePipeline(minst->Surf, data);\n            }",
                "            if (psp_surf_fx)\n            {\n                xEntRestorePipeline(minst->Surf, data);\n            }",
                1,
            )
            txt = txt.replace(
                "        if (minst->Surf)\n        {\n            xEntSetupPipeline(minst->Surf, minst->Data);\n        }",
                "        const bool psp_surf_fx = psp_surf_has_visual_fx(minst->Surf);\n"
                "        if (psp_surf_fx)\n        {\n            xEntSetupPipeline(minst->Surf, minst->Data);\n        }",
                1,
            )
            txt = txt.replace(
                "        if (minst->Surf)\n        {\n            xEntRestorePipeline(minst->Surf, minst->Data);\n        }",
                "        if (psp_surf_fx)\n        {\n            xEntRestorePipeline(minst->Surf, minst->Data);\n        }",
                1,
            )
            txt = txt.replace(
                "            xModelRenderSingle(minst);\n\n            if ((minst->PipeFlags & 0x10000) && oldfogtype != rwFOGTYPENAFOGTYPE)",
                "            if ((minst->Flags & 0x401) == 0x1 && !minst->Scale.x && !(minst->Flags & 0x80) &&\n"
                "                !psp_surf_fx && psp_bkt_default_cb && !psp_imodel_has_tex_override())\n"
                "            {\n"
                "                psp_bucket_eval_deferred(minst);\n"
                "                const bool psp_rgb = (minst->RedMultiplier != 1.0f || minst->GreenMultiplier != 1.0f || minst->BlueMultiplier != 1.0f);\n"
                "                const U8 psp_a = (U8)(minst->Alpha * 255.0f) & 0xFF;\n"
                "                const bool psp_mod = (psp_rgb || psp_a != 255);\n"
                "                if (psp_mod)\n"
                "                    psp_gu_set_instance_mod(minst->RedMultiplier, minst->GreenMultiplier, minst->BlueMultiplier, psp_a, psp_rgb ? 1 : 0, 1);\n"
                "                if (psp_ambient_pose_try_render(minst, oldmodel, data, minst->Mat, -1))\n"
                "                {\n"
                "                    if (psp_mod) psp_gu_clear_instance_mod();\n"
                "                }\n"
                "                else if (!psp_mod && psp_bkt_opaque_mat)\n"
                "                {\n"
                "                    PspDetailScope dp_r(PSP_DP_BO_REN);\n"
                "                    psp_imodel_render_bucket(data, oldmodel, minst->Mat);\n"
                "                }\n"
                "                else\n"
                "                {\n"
                "                    if (!psp_mod)\n"
                "                        psp_gu_set_instance_mod(minst->RedMultiplier, minst->GreenMultiplier, minst->BlueMultiplier, psp_a, psp_rgb ? 1 : 0, 1);\n"
                "                    { PspDetailScope dp_r(PSP_DP_BO_REN); psp_imodel_render_bucket(data, oldmodel, minst->Mat); }\n"
                "                    psp_gu_clear_instance_mod();\n"
                "                }\n"
                "            }\n"
                "            else\n"
                "            {\n"
                "                bool psp_amb_done = false;\n"
                "                if ((minst->Flags & 0x401) == 0x1 && minst->Scale.x > 0.0f &&\n"
                "                    minst->Scale.y > 0.0f && minst->Scale.z > 0.0f &&\n"
                "                    !(minst->Flags & 0x80) && !psp_surf_fx && psp_bkt_default_cb &&\n"
                "                    !psp_imodel_has_tex_override() && minst->Mat)\n"
                "                {\n"
                "                    RwMatrix psp_smat = *minst->Mat;\n"
                "                    psp_smat.right.x *= minst->Scale.x; psp_smat.right.y *= minst->Scale.x; psp_smat.right.z *= minst->Scale.x;\n"
                "                    psp_smat.up.x    *= minst->Scale.y; psp_smat.up.y    *= minst->Scale.y; psp_smat.up.z    *= minst->Scale.y;\n"
                "                    psp_smat.at.x    *= minst->Scale.z; psp_smat.at.y    *= minst->Scale.z; psp_smat.at.z    *= minst->Scale.z;\n"
                "                    const bool psp_rgb = (minst->RedMultiplier != 1.0f || minst->GreenMultiplier != 1.0f || minst->BlueMultiplier != 1.0f);\n"
                "                    const U8 psp_a = (U8)(minst->Alpha * 255.0f) & 0xFF;\n"
                "                    const bool psp_mod = (psp_rgb || psp_a != 255);\n"
                "                    if (psp_mod)\n"
                "                        psp_gu_set_instance_mod(minst->RedMultiplier, minst->GreenMultiplier, minst->BlueMultiplier, psp_a, psp_rgb ? 1 : 0, 1);\n"
                "                    if (psp_ambient_pose_try_render(minst, oldmodel, data, &psp_smat, -1))\n"
                "                    {\n"
                "                        psp_amb_done = true;\n"
                "                    }\n"
                "                    if (psp_mod) psp_gu_clear_instance_mod();\n"
                "                }\n"
                "                if (!psp_amb_done)\n"
                "                {\n"
                "                    psp_ambient_pose_ensure_bones(minst, oldmodel, minst->Mat);\n"
                "                    psp_imodel_expect_bucket_orig(oldmodel);\n"
                "                    xModelRenderSingle(minst);\n"
                "                    psp_imodel_expect_bucket_orig(NULL);\n"
                "                }\n"
                "            }\n\n"
                "            if ((minst->PipeFlags & 0x10000) && oldfogtype != rwFOGTYPENAFOGTYPE)",
                1,
            )
            old_alpha_draw = (
                "        if ((curPipeFlags & 0x30) == 0x30)\n"
                "        {\n"
                "            RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLFRONT);\n"
                "            xModelRenderSingle(minst);\n"
                "            RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);\n"
                "            xModelRenderSingle(minst);\n"
                "        }\n"
                "        else if ((curPipeFlags & 0xC) == 0x8)\n"
                "        {\n"
                "#if defined(PS2)\n"
                "            U8 oldAlphaCompare = PS2_MaskFrameBuffer_AlphaCompare(0xFFFFFFFF, 1);\n"
                "            xModelRenderSingle(minst);\n"
                "            PS2_MaskFrameBuffer_AlphaCompare(0, oldAlphaCompare);\n"
                "            xModelRenderSingle(minst);\n"
                "#else\n"
                "            iDrawSetFBMSK(0xFFFFFFFF);\n"
                "            xModelRenderSingle(minst);\n"
                "            iDrawSetFBMSK(0);\n"
                "            xModelRenderSingle(minst);\n"
                "#endif\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            xModelRenderSingle(minst);\n"
                "        }"
            )
            txt = txt.replace(
                "        layer = sAlphaList[sAlphaStart].Layer;\n"
                "        if (layer > maxLayer)\n"
                "            break;\n\n"
                "        minst = sAlphaList[sAlphaStart].MInst;\n"
                "        oldmodel = minst->Data;\n"
                "        minst->Data = sAlphaList[sAlphaStart].Data;",
                "        const U32 psp_raw_layer = sAlphaList[sAlphaStart].Layer;\n"
                "        layer = (S32)(psp_raw_layer >> 24);\n"
                "        if (layer > maxLayer)\n"
                "            break;\n\n"
                "        const int psp_alpha_cls = (int)(psp_raw_layer & 3u) - 1;\n"
                "        minst = sAlphaList[sAlphaStart].MInst;\n"
                "        oldmodel = minst->Data;\n"
                "        minst->Data = sAlphaList[sAlphaStart].Data;\n"
                "        if (psp_alpha_cls >= 0 && sPspAlphaSpheres)\n"
                "        {\n"
                "            minst->Data->worldBoundingSphere = sPspAlphaSpheres[(psp_raw_layer >> 2) & 0x1FFu];\n"
                "        }",
                1,
            )
            new_alpha_draw = (
                "        psp_imodel_expect_bucket_orig(oldmodel);\n"
                "        if ((curPipeFlags & 0x30) == 0x30)\n"
                "        {\n"
                "            if ((minst->Flags & 0x401) == 0x1 && !minst->Scale.x && !(minst->Flags & 0x80) && !psp_imodel_has_tex_override() && (!minst->Data->renderCallBack || minst->Data->renderCallBack == AtomicDefaultRenderCallBack))\n"
                "            {\n"
                "                bool dp_v = true;\n"
                "                int psp_cls = psp_alpha_cls;\n"
                "                if (psp_cls < 0)\n"
                "                {\n"
                "                    uint64_t dp_c0 = g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL;\n"
                "                    dp_v = !iModelCull(minst->Data, minst->Mat);\n"
                "                    if (dp_c0) psp_dp_add_us(PSP_DP_BO_CULL, dp_c0);\n"
                "                    psp_cls = psp_imodel_last_cull_pre_cls();\n"
                "                }\n"
                "                if (dp_v)\n"
                "                {\n"
                "                    psp_bucket_eval_deferred(minst);\n"
                "                    psp_ambient_pose_ensure_bones(minst, oldmodel, minst->Mat);\n"
                "                    const bool psp_rgb = (minst->RedMultiplier != 1.0f || minst->GreenMultiplier != 1.0f || minst->BlueMultiplier != 1.0f);\n"
                "                    const U8 psp_a = (U8)(minst->Alpha * 255.0f) & 0xFF;\n"
                "                    psp_gu_set_instance_mod(minst->RedMultiplier, minst->GreenMultiplier, minst->BlueMultiplier, psp_a, psp_rgb ? 1 : 0, 1);\n"
                "                    RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLFRONT);\n"
                "                    { PspDetailScope dp_r1(PSP_DP_BO_REN); psp_imodel_render_pre_cls(minst->Data, minst->Mat, psp_cls); }\n"
                "                    RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);\n"
                "                    { PspDetailScope dp_r2(PSP_DP_BO_REN); psp_imodel_render_pre_cls(minst->Data, minst->Mat, psp_cls); }\n"
                "                    psp_gu_clear_instance_mod();\n"
                "                }\n"
                "            }\n"
                "            else\n"
                "            {\n"
                "                psp_ambient_pose_ensure_bones(minst, oldmodel, minst->Mat);\n"
                "                RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLFRONT);\n"
                "                xModelRenderSingle(minst);\n"
                "                RwRenderStateSet(rwRENDERSTATECULLMODE, (void*)rwCULLMODECULLBACK);\n"
                "                xModelRenderSingle(minst);\n"
                "            }\n"
                "        }\n"
                "        else if ((curPipeFlags & 0xC) == 0x8)\n"
                "        {\n"
                "            psp_ambient_pose_ensure_bones(minst, oldmodel, minst->Mat);\n"
                "            iDrawSetFBMSK(0xFFFFFFFF);\n"
                "            xModelRenderSingle(minst);\n"
                "            iDrawSetFBMSK(0);\n"
                "            xModelRenderSingle(minst);\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            if ((minst->Flags & 0x401) == 0x1 && !minst->Scale.x && !(minst->Flags & 0x80) &&\n"
                "                !psp_surf_fx && !psp_imodel_has_tex_override() &&\n"
                "                minst->Data && (!minst->Data->renderCallBack || minst->Data->renderCallBack == AtomicDefaultRenderCallBack))\n"
                "            {\n"
                "                psp_bucket_eval_deferred(minst);\n"
                "                const bool psp_rgb = (minst->RedMultiplier != 1.0f || minst->GreenMultiplier != 1.0f || minst->BlueMultiplier != 1.0f);\n"
                "                const U8 psp_a = (U8)(minst->Alpha * 255.0f) & 0xFF;\n"
                "                const bool psp_mod = (psp_rgb || psp_a != 255);\n"
                "                if (psp_mod)\n"
                "                    psp_gu_set_instance_mod(minst->RedMultiplier, minst->GreenMultiplier, minst->BlueMultiplier, psp_a, psp_rgb ? 1 : 0, 1);\n"
                "                if (psp_ambient_pose_try_render(minst, oldmodel, minst->Data, minst->Mat, psp_alpha_cls))\n"
                "                {\n"
                "                    if (psp_mod) psp_gu_clear_instance_mod();\n"
                "                }\n"
                "                else if (!psp_mod && psp_imodel_try_skip_opaque_mat(minst->Data))\n"
                "                {\n"
                "                    PspDetailScope dp_r(PSP_DP_BO_REN);\n"
                "                    if (psp_alpha_cls >= 0) psp_imodel_render_pre_cls(minst->Data, minst->Mat, psp_alpha_cls);\n"
                "                    else psp_imodel_render_bucket(minst->Data, oldmodel, minst->Mat);\n"
                "                }\n"
                "                else\n"
                "                {\n"
                "                    if (!psp_mod)\n"
                "                        psp_gu_set_instance_mod(minst->RedMultiplier, minst->GreenMultiplier, minst->BlueMultiplier, psp_a, psp_rgb ? 1 : 0, 1);\n"
                "                    { PspDetailScope dp_r(PSP_DP_BO_REN); if (psp_alpha_cls >= 0) psp_imodel_render_pre_cls(minst->Data, minst->Mat, psp_alpha_cls); else psp_imodel_render_bucket(minst->Data, oldmodel, minst->Mat); }\n"
                "                    psp_gu_clear_instance_mod();\n"
                "                }\n"
                "            }\n"
                "            else\n"
                "            {\n"
                "                psp_ambient_pose_ensure_bones(minst, oldmodel, minst->Mat);\n"
                "                xModelRenderSingle(minst);\n"
                "            }\n"
                "        }"
            )
            if old_alpha_draw not in txt:
                raise ValueError("Expected post-fbmsk xModelBucket_RenderAlphaLayer anchor")
            txt = txt.replace(old_alpha_draw, new_alpha_draw, 1)
            txt = txt.replace(
                "        minst->Alpha = oldAlpha;",
                "        psp_imodel_expect_bucket_orig(NULL);\n"
                "        minst->Alpha = oldAlpha;",
                1,
            )
    elif rel_posix == "src/SB/Game/zNPCMgr.cpp":
        if "void zNPCMgr::ScenePostRender()" in txt and "psp_any_xtrarend" not in txt:
            txt = txt.replace(
                "void zNPCMgr::ScenePostRender()\n{\n"
                "    xLightKit_Enable(globals.player.ent.lightKit, globals.currWorld);",
                "void zNPCMgr::ScenePostRender()\n{\n"
                "    bool psp_any_xtrarend = false;\n"
                "    for (int i = 0; i < npclist.cnt; i++)\n"
                "    {\n"
                "        if (((zNPCCommon*)npclist.list[i])->flg_xtrarend & 0x1)\n"
                "        {\n"
                "            psp_any_xtrarend = true;\n"
                "            break;\n"
                "        }\n"
                "    }\n"
                "    if (!psp_any_xtrarend) return;\n"
                "    xLightKit_Enable(globals.player.ent.lightKit, globals.currWorld);",
                1,
            )
            txt = txt.replace(
                "        if (npc->model == NULL || !(npc->model->Flags & 0x400))\n"
                "        {\n"
                "            npc->RenderExtra();\n"
                "        }",
                "        if (npc->model == NULL || !(npc->model->Flags & 0x400))\n"
                "        {\n"
                "            npc->RenderExtra();\n"
                "        }",
                1,
            )
            txt = txt.replace(
                "void zNPCMgr::ScenePostParticleRender()\n{\n"
                "    xLightKit_Enable(globals.player.ent.lightKit, globals.currWorld);",
                "void zNPCMgr::ScenePostParticleRender()\n{\n"
                "    bool psp_any_xtrarend2 = false;\n"
                "    for (int i = 0; i < npclist.cnt; i++)\n"
                "    {\n"
                "        if (((zNPCCommon*)npclist.list[i])->flg_xtrarend & 0x2)\n"
                "        {\n"
                "            psp_any_xtrarend2 = true;\n"
                "            break;\n"
                "        }\n"
                "    }\n"
                "    if (!psp_any_xtrarend2) return;\n"
                "    xLightKit_Enable(globals.player.ent.lightKit, globals.currWorld);",
                1,
            )
        # CodeWarrior places xBase::id at offset 0 of polymorphic xNPCBasic; GCC Itanium ABI
        # places the vtable pointer at offset 0 and shifts xBase::id to +4.
        txt = txt.replace(
            "void* key = *(void**)(vitem);",
            "void* key = (void*)(uintptr_t)((xNPCBasic*)vitem)->id;",
            1,
        )
        txt = txt.replace(
            "key = *(U32*)vkey;",
            "key = ((xNPCBasic*)vkey)->id;",
            1,
        )
        txt = txt.replace(
            "item = *(U32*)vitem;",
            "item = ((xNPCBasic*)vitem)->id;",
            1,
        )
    elif rel_posix in (
        "src/SB/Game/zCamera.cpp",
        "src/SB/Game/zEntPlayer.cpp",
        "src/SB/Game/zUI.cpp",
        "src/SB/Game/zVolume.cpp",
    ):
        txt = re.sub(r"(?m)^char buffer\[16\];", "static char buffer[16];", txt)
        if rel_posix == "src/SB/Game/zUI.cpp":
            if "psp_detail_profile.h" not in txt and "void zUIRenderAll()" in txt:
                txt = txt.replace('#include "zUI.h"', '#include "zUI.h"\n#include "psp_detail_profile.h"', 1)
                txt = txt.replace(
                    "    for (S32 i = 0; i < (S32)sSortedCount; i++)\n    {\n        if (xEntIsVisible(sSorted[i]))",
                    "    for (S32 i = 0; i < (S32)sSortedCount; i++)\n    {\n        if (i + 4 < (S32)sSortedCount) __builtin_prefetch(sSorted[i + 4], 0, 0);\n        if (xEntIsVisible(sSorted[i]))",
                    1,
                )
                txt = txt.replace(
                    "                zUI_Render(sSorted[i]);",
                    "                psp_dp_inc(sSorted[i]->sasset->textureID ? PSP_DC_ZUI_TEX : PSP_DC_ZUI_MOD);\n"
                    "                zUI_Render(sSorted[i]);",
                    1,
                )
                txt = txt.replace(
                    "                        zUIFont_Render(sSorted[i]);",
                    "                        psp_dp_inc(PSP_DC_ZUI_FONT);\n                        zUIFont_Render(sSorted[i]);",
                    1,
                )
                txt = txt.replace(
                    "                    zUIFont_Render(sSorted[i]);",
                    "                    psp_dp_inc(PSP_DC_ZUI_FONT);\n                    zUIFont_Render(sSorted[i]);",
                    1,
                )
            txt = txt.replace('#include "zUI.h"', '#include "zUI.h"\n#include "psp_ui_layout.h"', 1)
            txt = txt.replace(
                "                F32 x1 = w * ui->sasset->pos.x / 640.0f;\n"
                "                F32 y1 = h * ui->sasset->pos.y / 480.0f;\n"
                "                F32 x2 = (F32)UI_SCREEN_WIDTH * (ui->sasset->pos.x + ui->sasset->dim[0]) / 640.0f;\n"
                "                F32 y2 = (F32)UI_SCREEN_HEIGHT * (ui->sasset->pos.y + ui->sasset->dim[1]) / 480.0f;",
                "                const zUIAsset& asset = *ui->sasset;\n"
                "                const F32 y1 = h * asset.pos.y / psp_ui::design_height;\n"
                "                const F32 y2 = h * (asset.pos.y + asset.dim[1]) / psp_ui::design_height;\n"
                "                F32 x1 = w * asset.pos.x / psp_ui::design_width;\n"
                "                F32 width = w * asset.dim[0] / psp_ui::design_width;\n"
                "                static const U32 textbox_texture = xStrHash(\"textbox_alpha2\");\n"
                "                const bool fills_screen = asset.dim[0] >= psp_ui::design_width &&\n"
                "                                          asset.dim[1] >= psp_ui::design_height;\n"
                "                if (!fills_screen && asset.textureID != textbox_texture)\n"
                "                {\n"
                "                    psp_ui::fit_sprite_width(x1, width);\n"
                "                }\n"
                "                const F32 x2 = x1 + width;", 1,
            )
            txt = txt.replace(
                "                xModelRender2D(*ui->model, r, from, to);",
                "                // Bamboo frames span the layout, with their original height.\n"
                "                static const U32 main_frame = xStrHash(\"ui_3dicon_bamboo_01\");\n"
                "                static const U32 settings_frame = xStrHash(\"ui_3dicon_bamboo_02\");\n"
                "                const bool is_frame = a.modelInfoID == main_frame || a.modelInfoID == settings_frame;\n"
                "                xModelRender2D(*ui->model, r, from, to,\n"
                "                               is_frame ? 1.0f / psp_ui::uniform_scale_x : 1.0f);", 1,
            )
            txt = txt.replace(
                "xGroup* sTaxiConfirmGrp;",
                "xGroup* sTaxiConfirmGrp;\n"
                "static _zUI* sPauseReturnGame;\n\n"
                "bool psp_ui::pause_shows_inventory()\n"
                "{\n"
                "    // The pause options can keep the same dispatcher state as the task list.\n"
                "    return zGameModeGet() == eGameMode_Pause &&\n"
                "           sPauseReturnGame && xEntIsVisible(sPauseReturnGame) &&\n"
                "           (!sConfirmation || !xEntIsVisible(sConfirmation));\n"
                "}", 1,
            )
            txt = txt.replace(
                '    id = xStrHash("TAXI CONFIRM UIF");',
                '    sPauseReturnGame = findUIFont(zsc, xStrHash("PAUSE RETURN GAME UIF"));\n\n'
                '    id = xStrHash("TAXI CONFIRM UIF");', 1,
            )
        if rel_posix == "src/SB/Game/zCamera.cpp":
            # PS2 FLY camera assets are already little-endian; skip GC big-endian byteswap.
            txt = txt.replace(
                "    for (i = 64; i > 0; i--)",
                "    for (i = 0; i > 0; i--)",
                1,
            )
        if rel_posix == "src/SB/Game/zEntPlayer.cpp":
            txt = '#include "psp_bubble_bounce.h"\n' + txt
            # Only mlist[8/9] in Bubble Bounce; mlist[7] Bubble Bash and other
            # xFXBubbleRender users keep the three-pass callback.
            bounce_start = txt.index("    S32 bone_index[2] = { 38, 42 };")
            txt = txt[:bounce_start] + txt[bounce_start:].replace(
                "RpAtomicSetRenderCallBack(m->Data, xFXBubbleRender);",
                "RpAtomicSetRenderCallBack(m->Data, pspFXBubbleBounceRender);", 1)
            # GC projected shadows handled NPC receivers. Our blob fallback must
            # explicitly query npcs_grid so it can land on breakable Tiki tops.
            txt = txt.replace(
                "    xShadowSimple_CacheInit(ent->simpShadow, ent, 80);",
                "    xShadowSimple_CacheInit(ent->simpShadow, ent, 80);\n"
                "    ent->simpShadow->flags |= 8;", 1,
            )
            txt = txt.replace(
                "            float jawval = xJaw_EvalData(player_talk.data, player_talk.time);",
                "            float jawval = xJaw_EvalData(player_talk.data, player_talk.time);\n"
                '            psp_port_trace_player_talk("sample", player_talk.sndid, player_talk.anim, player_talk.time, jawval);', 1,
            )
            txt = txt.replace(
                "    player_talk.anim = -1;\n    globals.player.ent.model->Anim->Single->BilinearLerp[0] = 0.0f;",
                '    psp_port_trace_player_talk("stop", player_talk.sndid, player_talk.anim, player_talk.time, 0.0f);\n'
                "    player_talk.anim = -1;\n    globals.player.ent.model->Anim->Single->BilinearLerp[0] = 0.0f;", 1,
            )
            txt = txt.replace(
                "    player_talk.data = xJaw_FindData(sndid);",
                '    psp_port_trace_player_talk("start", sndid, anim, 0.0f, 0.0f);\n'
                "    player_talk.data = xJaw_FindData(sndid);", 1,
            )
            # Prevent bored/tongue-out idle animations during dialogues or cutscenes.
            txt = txt.replace(
                "    return idle_tmr >= 5.0f &&",
                "    if (globals.player.ControlOff || player_talk.anim != -1) return 0;\n    return idle_tmr >= 5.0f &&",
                1,
            )
            # Mirror SpongeBob's jaw BilinearLerp[0] into active transition Blend slot so lips
            # animate immediately during the 0.15s transition into Talk01..Talk04.
            txt = txt.replace(
                "            globals.player.ent.model->Anim->Single->BilinearLerp[0] = jawval;",
                "            globals.player.ent.model->Anim->Single->BilinearLerp[0] = jawval;\n"
                "            if (globals.player.ent.model->Anim->Single->Blend && globals.player.ent.model->Anim->Single->Blend->State)\n"
                "                globals.player.ent.model->Anim->Single->Blend->BilinearLerp[0] = jawval;",
                1,
            )
            txt = txt.replace(
                "    xSTPreLoadScene(hopid, NULL, hip_or_hop);",
                '    xSTPreLoadScene(hopid, NULL, hip_or_hop);\n    psp_port_scene_checkpoint("spsb_preload", hopid);',
                1,
            )
            txt = txt.replace(
                "    xSTDisconnect(hopid, hip_or_hop);",
                '    psp_port_scene_checkpoint("spsb_loaded", hopid);\n    xSTDisconnect(hopid, hip_or_hop);\n    psp_port_scene_checkpoint("spsb_disconnected", hopid);',
                1,
            )
            txt = txt.replace(
                "    zEntPlayer_SNDInit();\n}",
                '    psp_port_scene_checkpoint("before_snd_init", 0);\n    zEntPlayer_SNDInit();\n    psp_port_scene_checkpoint("after_snd_init", 0);\n}',
                1,
            ).replace(
                "    zEntPlayer_SNDInit();\r\n}",
                '    psp_port_scene_checkpoint("before_snd_init", 0);\r\n    zEntPlayer_SNDInit();\r\n    psp_port_scene_checkpoint("after_snd_init", 0);\r\n}',
                1,
            )
            # SpatulaGrabCB leaves r.min_t uninitialized while passing flags=0x800 to xRayHitsScene.
            # On PSP/MIPS, stack garbage NaN in r.min_t poisoned xRayHitsGrid/xGridGetCell into
            # INT_MAX bounds and froze Golden Spatula pickup permanently.
            if "xRay3 r = {};" not in txt:
                old_spatula_ray = "    xCollis rcoll;\n    xLine3 line;\n    xRay3 r;\n    rcoll.flags = 0;"
                old_spatula_ray_crlf = old_spatula_ray.replace("\n", "\r\n")
                new_spatula_ray = "    xCollis rcoll;\n    xLine3 line;\n    xRay3 r = {};\n    r.min_t = 0.0f;\n    rcoll.flags = 0;"
                if old_spatula_ray in txt:
                    txt = txt.replace(old_spatula_ray, new_spatula_ray, 1)
                elif old_spatula_ray_crlf in txt:
                    txt = txt.replace(old_spatula_ray_crlf, new_spatula_ray.replace("\n", "\r\n"), 1)
                else:
                    raise ValueError("Expected SpatulaGrabCB xRay3 anchor in zEntPlayer.cpp")
            # Locked springboard (springflags & 0x4, e.g. B303 SPRING_08 -> SPRING_09 -> BOSS 04):
            # 1) Substep Jump_ChangeTimer/Jump_CurrGravity/vel.y at <= 1/60s alongside xEntApplyPhysics
            #    so PSP 20..40 FPS arcs match 60 Hz retail instead of falling 0.5..3.2 m short.
            # 2) Recenter horizontal launch position to <= 0.15 m of the springboard center (and sync
            #    bound.sph.center) so rim landings always trigger INV PLATFORM TRIG_05 on SPRING_08
            #    and clear the B303 Brain Shell (0.45 m from SPRING_09 center arc).
            if "psp_springboard_fix.h" not in txt:
                txt_lf = txt.replace("\r\n", "\n")
                txt_lf = '#include "psp_springboard_fix.h"\nstatic int sPspSpringboardGravHandled = 0;\n' + txt_lf
                old_sb_loop = (
                    "    dt = dt / num_updates;\n\n"
                    "    static xEntCollis old_collis;\n\n"
                    "    for (S32 updidx = 0; updidx < num_updates; updidx++)\n"
                    "    {\n"
                    "        xVec3 suboldpos = ent->frame->mat.pos;\n\n"
                    "        xEntApplyPhysics(ent, sc, dt);"
                )
                new_sb_loop = (
                    "    sPspSpringboardGravHandled = 0;\n"
                    "    const S32 psp_sb_locked =\n"
                    "        (globals.player.Jump_Springboard != NULL &&\n"
                    "         (globals.player.ControlOff & CONTROL_OWNER_SPRINGBOARD) &&\n"
                    "         !globals.player.cheat_mode && globals.player.JumpState == 2 &&\n"
                    "         globals.player.Jump_CurrGravity > 0.0f && !globals.player.IsCoptering &&\n"
                    "         strncmp(astate->Name, \"Bbash\", 5) != 0 &&\n"
                    "         strcmp(astate->Name, \"BbounceStart01\") != 0 &&\n"
                    "         strcmp(astate->Name, \"BbounceAttack01\") != 0)\n"
                    "            ? 1\n"
                    "            : 0;\n"
                    "    if (psp_sb_locked)\n"
                    "    {\n"
                    "        num_updates = psp_springboard_substeps(update_dt, num_updates);\n"
                    "    }\n"
                    "    dt = dt / num_updates;\n\n"
                    "    static xEntCollis old_collis;\n\n"
                    "    for (S32 updidx = 0; updidx < num_updates; updidx++)\n"
                    "    {\n"
                    "        xVec3 suboldpos = ent->frame->mat.pos;\n\n"
                    "        if (psp_sb_locked)\n"
                    "        {\n"
                    "            ent->frame->oldvel = ent->frame->vel;\n"
                    "            psp_springboard_step_gravity(&globals.player.Jump_ChangeTimer,\n"
                    "                                         &globals.player.Jump_CurrGravity,\n"
                    "                                         &ent->frame->vel.y,\n"
                    "                                         globals.player.s->JumpGravity,\n"
                    "                                         globals.player.g.Gravity,\n"
                    "                                         globals.player.s->GravSmooth, dt);\n"
                    "            sPspSpringboardGravHandled = 1;\n"
                    "        }\n"
                    "        xEntApplyPhysics(ent, sc, dt);"
                )
                if old_sb_loop not in txt_lf:
                    raise ValueError("Expected zEntPlayerUpdate substep anchor in zEntPlayer.cpp")
                txt_lf = txt_lf.replace(old_sb_loop, new_sb_loop, 1)

                old_sb_jct = "            if (globals.player.Jump_ChangeTimer)\n"
                new_sb_jct = "            if (!sPspSpringboardGravHandled && globals.player.Jump_ChangeTimer)\n"
                if old_sb_jct not in txt_lf:
                    raise ValueError("Expected Jump_ChangeTimer anchor in zEntPlayer.cpp")
                txt_lf = txt_lf.replace(old_sb_jct, new_sb_jct, 1)

                old_sb_jcg = (
                    "            if (globals.player.Jump_CurrGravity &&\n"
                    "                (globals.player.JumpState == 2 || globals.player.JumpState == 1))"
                )
                new_sb_jcg = (
                    "            if (!sPspSpringboardGravHandled && globals.player.Jump_CurrGravity &&\n"
                    "                (globals.player.JumpState == 2 || globals.player.JumpState == 1))"
                )
                if old_sb_jcg not in txt_lf:
                    raise ValueError("Expected Jump_CurrGravity anchor in zEntPlayer.cpp")
                txt_lf = txt_lf.replace(old_sb_jcg, new_sb_jcg, 1)

                old_sb_jend = (
                    "            if (globals.player.JumpState == 0 || globals.player.JumpState == 1)\n"
                    "            {\n"
                    "                globals.player.CanJump = 1;\n"
                    "                globals.player.IsJumping = 0;\n"
                    "                globals.player.WasDJumping = globals.player.IsDJumping;\n"
                    "                globals.player.IsDJumping = 0;\n"
                    "            }\n"
                    "        }\n"
                    "    }\n"
                    "}"
                )
                new_sb_jend = (
                    "            if (globals.player.JumpState == 0 || globals.player.JumpState == 1)\n"
                    "            {\n"
                    "                globals.player.CanJump = 1;\n"
                    "                globals.player.IsJumping = 0;\n"
                    "                globals.player.WasDJumping = globals.player.IsDJumping;\n"
                    "                globals.player.IsDJumping = 0;\n"
                    "            }\n"
                    "        }\n"
                    "    }\n"
                    "    sPspSpringboardGravHandled = 0;\n"
                    "}"
                )
                if old_sb_jend not in txt_lf:
                    raise ValueError("Expected zEntPlayerJumpUpdate end anchor in zEntPlayer.cpp")
                txt_lf = txt_lf.replace(old_sb_jend, new_sb_jend, 1)

                old_sb_bounce = (
                    "    if (plat->passet->sb.springflags & 0x4)\n"
                    "    {\n"
                    "        zEntPlayerControlOff((zControlOwner)0x4000);\n"
                    "    }"
                )
                new_sb_bounce = (
                    "    if (plat->passet->sb.springflags & 0x4)\n"
                    "    {\n"
                    "        zEntPlayerControlOff((zControlOwner)0x4000);\n"
                    "        sPspSpringboardGravHandled = 1;\n"
                    "        if (plat->model && plat->model->Mat)\n"
                    "        {\n"
                    "            psp_springboard_recenter_launch(\n"
                    "                &ent->frame->mat.pos.x, &ent->frame->mat.pos.z,\n"
                    "                &ent->bound.sph.center.x, &ent->bound.sph.center.z,\n"
                    "                plat->model->Mat->pos.x, plat->model->Mat->pos.z);\n"
                    "        }\n"
                    "    }"
                )
                if old_sb_bounce not in txt_lf:
                    raise ValueError("Expected do_bounce springflags anchor in zEntPlayer.cpp")
                txt_lf = txt_lf.replace(old_sb_bounce, new_sb_bounce, 1)
                txt = txt_lf
    elif rel_posix == "src/SB/Core/x/xFX.cpp":
        if "if (active_ribbons_size == 0) return;" not in txt and "void xFXRibbonRender()" in txt:
            txt = txt.replace(
                "void xFXRibbonRender()\n{\n    sort_ribbons();",
                "void xFXRibbonRender()\n{\n    if (active_ribbons_size == 0)\n    {\n        return;\n    }\n    sort_ribbons();",
                1,
            )
        if "psp_gu_sphere_visible" not in txt and "void xFXAuraRender()" in txt:
            old_aura = (
                "void xFXAuraRender()\n"
                "{\n"
                "    S32 fogstate;\n"
                "    _xFXAura* ap;\n"
                "    _xFXAuraAngle* auraAng;\n\n"
                "    if (gAuraTex != NULL)\n"
                "    {\n"
                "        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, (void*)gAuraTex->raster);\n"
                "        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)0x5);\n"
                "        RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)0x2);\n"
                "        RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)0x0);\n"
                "        RwRenderStateGet(rwRENDERSTATEFOGENABLE, &fogstate);\n"
                "        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)0x0);\n\n"
                "        ap = sAura;\n\n"
                "        for (S32 i = 0; i < 32; i++)\n"
                "        {\n"
                "            if (ap->frame == gFrameCount)\n"
                "            {\n"
                "                auraAng = &sAuraAngle[0];\n"
                "                RenderRotatedBillboard(&ap->pos, auraAng, 1, ap->size, ap->size, ap->color, 0);\n"
                "                auraAng = &sAuraAngle[1];\n"
                "                RenderRotatedBillboard(&ap->pos, auraAng, 1, ap->size, ap->size, ap->color, 1);\n"
                "            }\n"
                "            ap++;\n"
                "        }\n\n"
                "        RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)0x5);\n"
                "        RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)0x6);\n"
                "        RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)fogstate);\n\n"
                "        ap = sAura;\n\n"
                "        for (S32 i = 0; i < 32; i++)\n"
                "        {\n"
                "            if (ap->frame == gFrameCount && ap->parent != 0)\n"
                "            {\n"
                "                zEntPickup_RenderOne((xEnt*)ap->parent);\n"
                "            }\n"
                "            ap++;\n"
                "        }\n"
                "    }\n"
                "}"
            )
            new_aura = (
                "void xFXAuraRender()\n"
                "{\n"
                "    if (gAuraTex == NULL)\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    RwCamera* cam = (RwCamera*)RwEngineInstance->curCamera;\n"
                "    xMat4x3* cammat = cam ? (xMat4x3*)&((RwFrame*)cam->object.object.parent)->modelling : NULL;\n"
                "    if (cammat == NULL)\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    U8 vis_idx[32];\n"
                "    S32 vis_cnt = 0;\n"
                "    for (S32 i = 0; i < 32; i++)\n"
                "    {\n"
                "        const _xFXAura& a = sAura[i];\n"
                "        if (a.frame == gFrameCount && psp_gu_sphere_visible(a.pos.x, a.pos.y, a.pos.z, a.size * 0.75f + 2.5f))\n"
                "        {\n"
                "            vis_idx[vis_cnt++] = (U8)i;\n"
                "        }\n"
                "    }\n"
                "    if (vis_cnt == 0)\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    RxObjSpace3DVertex* const s_aura_verts = gRenderBuffer.m_vertex;\n"
                "    const xVec3* rt = &cammat->right;\n"
                "    const xVec3* up = &cammat->up;\n"
                "    const F32 nearclip = 0.1f + cam->nearPlane;\n"
                "    const F32 pulse_w = 0.5f * (1.0f + sAuraPulse[0]);\n"
                "    const F32 pulse_h = 0.5f * (1.0f + sAuraPulse[1]);\n"
                "    U32 nverts = 0;\n"
                "    for (S32 vi = 0; vi < vis_cnt; vi++)\n"
                "    {\n"
                "        const _xFXAura* ap = &sAura[vis_idx[vi]];\n"
                "        xVec3 myat;\n"
                "        xVec3Sub(&myat, &ap->pos, &cammat->pos);\n"
                "        F32 camdist = xVec3Normalize(&myat, &myat);\n"
                "        if (camdist < nearclip)\n"
                "        {\n"
                "            continue;\n"
                "        }\n"
                "        F32 at_offset = -2.0f + camdist;\n"
                "        if (at_offset <= nearclip) at_offset = nearclip;\n"
                "        F32 scale = at_offset / camdist;\n"
                "        xVec3 v;\n"
                "        xVec3SMul(&v, &myat, at_offset - camdist);\n"
                "        xVec3Add(&v, &ap->pos, &v);\n"
                "        F32 dx = (ap->size * pulse_w) * scale;\n"
                "        F32 dy = (ap->size * pulse_h) * scale;\n"
                "        F32 ndy = -dy;\n"
                "        iColor_tag tint = ap->color;\n"
                "        for (U32 pass = 0; pass < 2; pass++)\n"
                "        {\n"
                "            const _xFXAuraAngle* rot = &sAuraAngle[pass];\n"
                "            const F32 zero = pass ? 0.999f : 0.0f;\n"
                "            const F32 one = pass ? 0.0f : 0.999f;\n"
                "            RxObjSpace3DVertex* vp = &s_aura_verts[nverts];\n"
                "            xVec3 rtv, upv;\n"
                "            xVec3SMul(&rtv, rt, -dx * rot->ss);\n"
                "            xVec3SMul(&upv, up, ndy * rot->cc);\n"
                "            RwIm3DVertexSetPos(&vp[0], upv.x + (v.x + rtv.x), upv.y + (v.y + rtv.y), upv.z + (v.z + rtv.z));\n"
                "            RwIm3DVertexSetRGBA(&vp[0], tint.r, tint.g, tint.b, tint.a);\n"
                "            RwIm3DVertexSetUV(&vp[0], zero, zero);\n"
                "            xVec3SMul(&rtv, rt, dx * rot->cc);\n"
                "            xVec3SMul(&upv, up, ndy * rot->ss);\n"
                "            RwIm3DVertexSetPos(&vp[1], upv.x + (v.x + rtv.x), upv.y + (v.y + rtv.y), upv.z + (v.z + rtv.z));\n"
                "            RwIm3DVertexSetRGBA(&vp[1], tint.r, tint.g, tint.b, tint.a);\n"
                "            RwIm3DVertexSetUV(&vp[1], one, zero);\n"
                "            xVec3SMul(&rtv, rt, -dx * rot->cc);\n"
                "            xVec3SMul(&upv, up, dy * rot->ss);\n"
                "            RwIm3DVertexSetPos(&vp[2], upv.x + (v.x + rtv.x), upv.y + (v.y + rtv.y), upv.z + (v.z + rtv.z));\n"
                "            RwIm3DVertexSetRGBA(&vp[2], tint.r, tint.g, tint.b, tint.a);\n"
                "            RwIm3DVertexSetUV(&vp[2], zero, one);\n"
                "            vp[3] = vp[2];\n"
                "            xVec3SMul(&rtv, rt, dx * rot->cc);\n"
                "            xVec3SMul(&upv, up, ndy * rot->ss);\n"
                "            RwIm3DVertexSetPos(&vp[4], upv.x + (v.x + rtv.x), upv.y + (v.y + rtv.y), upv.z + (v.z + rtv.z));\n"
                "            RwIm3DVertexSetRGBA(&vp[4], tint.r, tint.g, tint.b, tint.a);\n"
                "            RwIm3DVertexSetUV(&vp[4], one, zero);\n"
                "            xVec3SMul(&rtv, rt, dx * rot->ss);\n"
                "            xVec3SMul(&upv, up, dy * rot->cc);\n"
                "            RwIm3DVertexSetPos(&vp[5], upv.x + (v.x + rtv.x), upv.y + (v.y + rtv.y), upv.z + (v.z + rtv.z));\n"
                "            RwIm3DVertexSetRGBA(&vp[5], tint.r, tint.g, tint.b, tint.a);\n"
                "            RwIm3DVertexSetUV(&vp[5], one, one);\n"
                "            nverts += 6;\n"
                "        }\n"
                "    }\n"
                "    if (nverts > 0)\n"
                "    {\n"
                "        S32 fogstate;\n"
                "        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, (void*)gAuraTex->raster);\n"
                "        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)0x5);\n"
                "        RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)0x2);\n"
                "        RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)0x0);\n"
                "        RwRenderStateGet(rwRENDERSTATEFOGENABLE, &fogstate);\n"
                "        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)0x0);\n"
                "        RwIm3DTransform(s_aura_verts, nverts, NULL, rwIM3D_VERTEXUV | rwIM3D_VERTEXXYZ);\n"
                "        RwIm3DRenderPrimitive(rwPRIMTYPETRILIST);\n"
                "        RwIm3DEnd();\n"
                "        RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)0x5);\n"
                "        RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)0x6);\n"
                "        RwRenderStateSet(rwRENDERSTATEZTESTENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATEZWRITEENABLE, (void*)0x1);\n"
                "        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)fogstate);\n"
                "    }\n"
                "    for (S32 vi = 0; vi < vis_cnt; vi++)\n"
                "    {\n"
                "        _xFXAura* ap = &sAura[vis_idx[vi]];\n"
                "        if (ap->parent != 0)\n"
                "        {\n"
                "            zEntPickup_RenderOne((xEnt*)ap->parent);\n"
                "        }\n"
                "    }\n"
                "}"
            )
            txt_lf = txt.replace("\r\n", "\n")
            if old_aura in txt_lf:
                txt = txt_lf.replace(old_aura, new_aura, 1)
            else:
                raise ValueError("Expected xFXAuraRender block in xFX.cpp")
        txt += ('\n#include "psp_bubble_bounce.h"\n'
                'RpAtomic* pspFXBubbleBounceRender(RpAtomic* atomic)\n{\n'
                '    return psp_bubble_bounce_render(atomic, BFX + bfx_curr);\n}\n')
    elif rel_posix == "src/SB/Game/zEntPlayerAnimationTables.inl":
        # Allow SpongeBob to transition into Talk01..Talk04 even if a conversation triggers
        # while moving or landing. Scope to his table: Sandy has different idle names.
        start = txt.index("xAnimTable* zEntPlayer_AnimTable()")
        end = txt.index("xAnimTable* zSpongeBobTongue_AnimTable()", start)
        table = txt[start:end]
        def expand_talk_sources(match: re.Match) -> str:
            states = match[2].split()
            for state in ("Walk01", "Run01", "Run02", "Run03", "SlipRun01",
                          "Land01", "LandRun01", "LandHigh01"):
                if state not in states:
                    states.append(state)
            return match[1] + " ".join(states) + " " + match[3]
        table, count = re.subn(
            r'(xAnimTableNewTransition\(\s*animTable,\s*")([^"]+)(",\s*"Talk0[1-4]",\s*TalkCheck\b)',
            expand_talk_sources, table,
        )
        if count != 4:
            raise ValueError(f"Expected four SpongeBob Talk transitions, found {count}")
        txt = txt[:start] + table + txt[end:]
    elif rel_posix == "src/SB/Game/zMain.h":
        txt = re.sub(r"\bvoid\s+main\s*\(\s*S32\s+argc\s*,\s*char\*\*\s+argv\s*\)", "void bfbb_main(S32 argc, char** argv)", txt)
    elif rel_posix == "src/SB/Game/zMain.cpp":
        txt = re.sub(r"\bvoid\s+main\s*\(\s*S32\s+argc\s*,\s*char\*\*\s+argv\s*\)", "void bfbb_main(S32 argc, char** argv)", txt)
        # In Stage 1 (before boot.HIP is present), hand off cleanly to psp_port_on_boot_hip_missing()
        # instead of dereferencing NULL assets from missing boot.HIP.
        txt = txt.replace(
            "    xSTPreLoadScene('BOOT', NULL, 0x1);",
            "    if (!xSTPreLoadScene('BOOT', NULL, 0x1)) { psp_port_on_boot_hip_missing(); xMemPopBase(xMemGetBase() - 1); return; }",
            1,
        )
        # Allow clean exit from zMainLoop when psp_port_should_exit() triggers (HOME / autoexit.txt)
        # OR when the user chooses START -> Exit game and MN/MNU3.HIP is not present on disk.
        txt = txt.replace(
            "                newGameSceneID = zMenuLoop();\n"
            "                zMenuExit();",
            "                newGameSceneID = zMenuLoop();\n"
            "                zMenuExit();\n"
            "                if (psp_port_should_exit()) {\n"
            "                    xSTUnLoadScene('MNU5', 1);\n"
            "                    xSTUnLoadScene('MNU4', 1);\n"
            "                    xSTUnLoadScene('PLAT', 1);\n"
            "                    xSTUnLoadScene('BOOT', 1);\n"
            "                    xSTUnLoadScene('FONT', 1);\n"
            "                    while (xMemGetBase() > 0) { xMemPopBase(xMemGetBase() - 1); }\n"
            "                    break;\n"
            "                }",
            1,
        )
        txt = txt.replace(
            "            zGameInit(gameSceneID);",
            "            if (gameSceneID == 'HB00' && !psp_port_has_scene('HB00')) {\n"
            "                gameSceneID = 'HB02';\n"
            "            }\n"
            "            zGameInit(gameSceneID);",
            1,
        )
        txt = txt.replace(
            "            zGameExit();",
            '            psp_port_log_exit_step("zGameExit:begin");\n'
            "            zGameExit();\n"
            '            psp_port_log_exit_step("zGameExit:done");\n'
            "            if (psp_port_should_exit() || (sShowMenuOnBoot && !psp_port_has_menu_scene())) {\n"
            '                psp_port_log_exit_step("unload_static_scenes:begin");\n'
            "                xSTUnLoadScene('MNU5', 1);\n"
            "                xSTUnLoadScene('MNU4', 1);\n"
            "                xSTUnLoadScene('PLAT', 1);\n"
            "                xSTUnLoadScene('BOOT', 1);\n"
            "                xSTUnLoadScene('FONT', 1);\n"
            '                psp_port_log_exit_step("xMemPopBase:begin");\n'
            "                while (xMemGetBase() > 0) { xMemPopBase(xMemGetBase() - 1); }\n"
            '                psp_port_log_exit_step("zMainLoop:break");\n'
            "                break;\n"
            "            }",
            1,
        )
        txt = txt.replace(
            "    zMainLoop();\n"
            "    zNPCMgr_Shutdown();",
            "    zMainLoop();\n"
            '    psp_port_log_exit_step("engine_shutdown:begin");\n'
            "    zNPCMgr_Shutdown();",
            1,
        )
    elif rel_posix == "src/SB/Game/zSaveLoad.cpp":
        txt = txt.replace("\r\n", "\n")
        if '#include "psp_localization.h"' not in txt:
            txt = txt.replace('#include "zSaveLoad.h"', '#include "zSaveLoad.h"\n#include "psp_localization.h"', 1)
        txt = txt.replace(
            "        strcpy(build_txt, SAVE_LOAD_CORRUPT_LABEL);",
            "        strcpy(build_txt, psp_loc_sys_corrupt_save());",
            1,
        )
        txt = txt.replace(
            "strcmp(current_name, SAVE_LOAD_CORRUPT_LABEL) != 0",
            "strcmp(current_name, psp_loc_sys_corrupt_save()) != 0",
            1,
        )
        txt = txt.replace(
            '        if (zSaveLoadGameTable[i].size == 1)\n        {\n            strcpy(displaySizeUnit, "block");\n        }\n        else\n        {\n            strcpy(displaySizeUnit, "blocks");\n        }',
            '        strcpy(displaySizeUnit, psp_loc_sys_block_word(zSaveLoadGameTable[i].size));',
            1,
        )
        # Allow HOME exit while inside Save/Load prompts or loops so PSP never hangs on "Please wait...".
        if "psp_port_should_exit()" not in txt:
            txt = txt.replace(
                "void zSaveLoad_Tick()\n{\n",
                "void zSaveLoad_Tick()\n{\n    if (psp_port_should_exit()) { promptSel = 4; return; }\n",
                1,
            )
            txt = txt.replace("while (state != 6)", "while (state != 6 && !psp_port_should_exit())")
            txt = txt.replace("while (zSaveLoad_CardCount() == 0)", "while (zSaveLoad_CardCount() == 0 && !psp_port_should_exit())")
    elif rel_posix == "src/SB/Game/zVar.cpp":
        txt = txt.replace("\r\n", "\n")
        if '#include "psp_localization.h"' not in txt:
            txt = txt.replace('#include "zVar.h"', '#include "zVar.h"\n#include "psp_localization.h"', 1)
        txt = txt.replace('strcpy(buffer, "A or B");', 'strcpy(buffer, psp_loc_sys_a_or_b());', 1)
        txt = txt.replace("sprintf(buffer, \"%c\", 'A' + (badCardCount - 1));",
                          "sprintf(buffer, \"%d\", badCardCount);", 1)
        txt = txt.replace("sprintf(buffer, \"%c\", 'A' + zSaveLoadGetAutoSaveCard());",
                          "sprintf(buffer, \"%d\", zSaveLoadGetAutoSaveCard() + 1);", 1)
        txt = txt.replace("sprintf(buffer, \"%c\", 'A' + zSaveLoad_getcard());",
                          "sprintf(buffer, \"%d\", zSaveLoad_getcard() + 1);", 1)
        txt = txt.replace(
            "    char* var_text_MCPS2MaxSpace()\n    {\n        // Yes... this matches. Probably just stripped out during porting since it\n        // was a PS2 thing.\n        static char buffer[0x0C];\n        sprintf(buffer, \"%d\", 0);\n        return buffer;\n    }",
            "    char* var_text_MCPS2MaxSpace()\n    {\n        static char buffer[0x0C];\n        S32 need = zSaveLoad_getMCneeded();\n        sprintf(buffer, \"%d\", (need > 0) ? (need * 3) : 192);\n        return buffer;\n    }",
            1,
        )
        txt = txt.replace(
            "    char* var_text_MCPS2MinSpace()\n    {\n        static char buffer[0x0C];\n        sprintf(buffer, \"%d\", 0);\n        return buffer;\n    }",
            "    char* var_text_MCPS2MinSpace()\n    {\n        static char buffer[0x0C];\n        S32 need = zSaveLoad_getMCneeded();\n        sprintf(buffer, \"%d\", (need > 0) ? need : 64);\n        return buffer;\n    }",
            1,
        )
        txt = txt.replace('sprintf(buffer, "Empty");', 'sprintf(buffer, "%s", psp_loc_sys_empty());', 1)
        old_mc_access = (
            "        static char* state_text[4] =\n"
            "        {\n"
            '            "Accessing",\n'
            '            "Loading data",\n'
            '            "Saving data",\n'
            '            "Formatting memory card"\n'
            "        };\n"
            "        return state_text[zSaveLoad_getMCAccessType()];"
        )
        txt = txt.replace(old_mc_access, "        return (char*)psp_loc_sys_mc_access(zSaveLoad_getMCAccessType());", 1)
    elif rel_posix == "src/SB/Core/x/xTRC.cpp":
        txt = txt.replace("\r\n", "\n")
        txt = txt.replace(
            '"The analog controller (DUALSHOCK\\xAE" "2) in controller port 1 has been "\n                       "removed. Reinsert the analog controller (DUALSHOCK\\xAE" "2) to continue "\n                       "with the game."',
            '"PSP controls are not responding. Check the PSP to continue with the game."',
        ).replace(
            '"The DUALSHOCK\\xAE" "2 analog controller in controller port 1 has been "\n                       "removed. Reinsert the DUALSHOCK\\xAE" "2 analog controller to continue "\n                       "with the game."',
            '"PSP controls are not responding. Check the PSP to continue with the game."',
        ).replace(
            '"INSERT ANALOG CONTROLLER (DUALSHOCK_2) INTO CONTROLLER PORT 1"',
            '"PSP controls are not detected."',
        ).replace(
            '"The controller in controller port 1 is an unknown type. Connect a "\n                       "standard controller to continue with the game."',
            '"Unsupported PSP input state. Check the PSP to continue with the game."',
        )
    elif rel_posix == "src/SB/Game/zEntSimpleObj.cpp":
        if "psp_prop_use_early_lod" not in txt:
            txt = txt.replace("\r\n", "\n")
            anchors = {
                "    U8 padA; // 0x23": "    U8 prop_flags; // 0x23",
                "    U32 padB; // 0x3C": "    U32 subpixel_hidden; // 0x3C",
                "    sMgrCount = 0;":
                    "    const unsigned prop_flags = psp_port_prop_render_flags(0);\n"
                    "    sMgrCount = 0;",
                "                entList[i]->baseFlags |= 0x80;\n"
                "                tempEntList[tempEntCount] = entList[i];\n"
                "                tempEntCount++;":
                    "                entList[i]->baseFlags |= 0x80;\n"
                    "                if (entList[i]->model && !entList[i]->model->Next && !entList[i]->anim &&\n"
                    "                    psp_port_simp_is_merged(entList[i]->id))\n"
                    "                {\n"
                    "                    xEntUpdate(entList[i], globals.sceneCur, 0.0f);\n"
                    "                }\n"
                    "                else\n"
                    "                {\n"
                    "                    tempEntList[tempEntCount] = entList[i];\n"
                    "                    tempEntCount++;\n"
                    "                }",
                "            smgr->lastlod = 0xFF;": '''            smgr->lastlod = 0xFF;
            const xModelInstance* instance = tempEntList[i]->model;
            xModelBucket** first_lod = smgr->lodBucket[1];
            smgr->prop_flags = 0;
            smgr->subpixel_hidden = 0;
            const bool psp_cutout_decor =
                ((instance->PipeFlags & 0xC) == 0) &&
                (((instance->PipeFlags >> 8) & 0xFF) == 0x65) &&
                ((instance->PipeFlags >> 24) >= 0x80);
            if (prop_flags && !instance->Next && !instance->Surf && !tempEntList[i]->anim &&
                (!(instance->PipeFlags & 0xFF00) || psp_cutout_decor))
            {
                if (!(instance->PipeFlags & 0xFF00) && (prop_flags & PSP_PROP_EARLY_LOD) && first_lod && *first_lod &&
                    (*first_lod)->OriginalData && psp_port_can_use_prop_lod(model, (*first_lod)->OriginalData))
                    smgr->prop_flags |= PSP_PROP_EARLY_LOD;
                if ((prop_flags & PSP_PROP_CULL_SUBPIXEL) && tempEntList[i]->baseType == eBaseTypeStatic &&
                    !tempEntList[i]->linkCount &&
                    (!tempEntList[i]->chkby || smgr->worldBound.r <= 1.5f) &&
                    psp_port_can_use_prop_lod(model, NULL))
                {
                    smgr->prop_flags |= PSP_PROP_CULL_SUBPIXEL;
                    if (!(instance->PipeFlags & 0xFF00))
                    {
                        F32 scaled_sq = psp_prop_scaled_norender_dist(smgr->lodDist[3], smgr->worldBound.r);
                        if (scaled_sq == 0.0f && psp_port_is_draw_distance_scene())
                        {
                            scaled_sq = psp_prop_default_norender_dist(
                                smgr->lodDist[3], smgr->worldBound.r, tempEntList[i]->chkby != 0);
                        }
                        if (scaled_sq > 0.0f)
                        {
                            smgr->lodDist[3] = scaled_sq;
                            const F32 fade_end = xsqrt(scaled_sq);
                            tempEntList[i]->model->FadeEnd = fade_end;
                            tempEntList[i]->model->FadeStart = fade_end > 6.0f ? (fade_end - 6.0f) : 0.0f;
                        }
                    }
                }
            }''',
                "    campos = &globals.camera.mat.pos;":
                    "    const unsigned prop_flags = psp_port_prop_render_flags(1);\n"
                    "    const F32 psp_dd_rad = psp_gu_active_draw_distance_radial();\n"
                    "    campos = &globals.camera.mat.pos;",
                "        ent = smgr->ent;\n"
                "        if (xEntIsVisible(ent) != 0U)\n"
                "        {\n"
                "            camdist2 = SQR(campos->x - smgr->worldBound.center.x) +\n"
                "                       SQR(campos->y - smgr->worldBound.center.y) +\n"
                "                       SQR(campos->z - smgr->worldBound.center.z);\n"
                "            if (!(camdist2 > smgr->lodDist[3]) && (iModelSphereCull(&smgr->worldBound) == 0))":
                    "        camdist2 = SQR(campos->x - smgr->worldBound.center.x) +\n"
                    "                   SQR(campos->y - smgr->worldBound.center.y) +\n"
                    "                   SQR(campos->z - smgr->worldBound.center.z);\n"
                    "        if (camdist2 > smgr->lodDist[3]) continue;\n"
                    "        if (psp_dd_rad > 0.0f)\n"
                    "        {\n"
                    "            const F32 dd_lim = psp_dd_rad + smgr->worldBound.r;\n"
                    "            if (camdist2 > dd_lim * dd_lim) continue;\n"
                    "        }\n"
                    "        ent = smgr->ent;\n"
                    "        if (xEntIsVisible(ent) != 0U)\n"
                    "        {\n"
                    "            const int psp_sph_cls = psp_imodel_sphere_cull_cls(&smgr->worldBound);\n"
                    "            if (psp_sph_cls >= 0)",
                "                smgr->lastlod = picklod;": '''                // Keep the original LOD and RNG state for gameplay. Only the
                // bucket submitted for this draw may use the earlier transition.
                const unsigned active_flags = model->Alpha == 1.0f ? prop_flags & smgr->prop_flags : 0;
                const xVec3& center = smgr->worldBound.center;
                smgr->subpixel_hidden = (active_flags & PSP_PROP_CULL_SUBPIXEL) &&
                    psp_port_skip_subpixel_prop(center.x, center.y, center.z,
                        smgr->worldBound.r, smgr->subpixel_hidden);
                const bool use_early_lod = !smgr->subpixel_hidden && picklod == 0 &&
                    (active_flags & PSP_PROP_EARLY_LOD) &&
                    psp_prop_use_early_lod(camdist2, smgr->lodDist[0], smgr->worldBound.r,
                                          smgr->lastlod == 1);
                smgr->lastlod = use_early_lod ? 1 : picklod;''',
                "                xLightKit_Enable(ent->lightKit, globals.currWorld);":
                    "                if (ent->lightKit != gLastLightKit) xLightKit_Enable(ent->lightKit, globals.currWorld);",
                "        xLightKit_Enable(sSimpleCustomList[var_r30]->lightKit, globals.currWorld);\n        temp_r3 = sSimpleCustomList[var_r30];":
                    "        temp_r3 = sSimpleCustomList[var_r30];\n        if (temp_r3->lightKit != gLastLightKit) xLightKit_Enable(temp_r3->lightKit, globals.currWorld);",
                "                zEntSimpleObj_Render(ent);": '''                if (use_early_lod)
                {
                    xModelBucket** authored_bucket = model->Bucket;
                    RpAtomic* authored_data = model->Data;
                    model->Bucket = smgr->lodBucket[1];
                    model->Data = (*model->Bucket)->OriginalData;
                    if (!ent->anim)
                        psp_imodel_seed_cull(model->Data, model->Mat,
                                             smgr->worldBound.center.x, smgr->worldBound.center.y,
                                             smgr->worldBound.center.z, smgr->worldBound.r * 0.90909094f,
                                             psp_sph_cls);
                    zEntSimpleObj_Render(ent);
                    model->Data = authored_data;
                    model->Bucket = authored_bucket;
                    psp_port_count_early_prop_lod();
                }
                else if (!smgr->subpixel_hidden)
                {
                    if (!ent->anim)
                        psp_imodel_seed_cull(model->Data, model->Mat,
                                             smgr->worldBound.center.x, smgr->worldBound.center.y,
                                             smgr->worldBound.center.z, smgr->worldBound.r * 0.90909094f,
                                             psp_sph_cls);
                    zEntSimpleObj_Render(ent);
                }''',
                "                if ((ent->anim != NULL) && (zGameIsPaused() == 0))": '''                if ((ent->anim != NULL) && (zGameIsPaused() == 0))
                {
                    duration = iAnimDuration(ent->anim);
                    ent->animTime += dt;
                    if (ent->animTime >= duration)
                    {
                        ent->animTime -= duration;
                    }
                    if (!ent->linkCount && !ent->chkby &&
                        !model->Next && !model->Surf &&
                        !model->Scale.x && !(model->Flags & 0x80) &&
                        ent->animTime > dt &&
                        model->Alpha == 1.0f && model->RedMultiplier == 1.0f &&
                        model->GreenMultiplier == 1.0f && model->BlueMultiplier == 1.0f &&
                        psp_ambient_pose_prepare(model, model->Data, ent->anim, ent->animTime, duration))
                    {
                    }
                    else
                    {
                        q0 = (xQuat*)giAnimScratch;
                        t0 = (xVec3*)(q0 + IANIM_MAXBONES);
                        iAnimEval(ent->anim, ent->animTime, 0U, t0, q0);
                        model = ent->model;
                        iModelAnimMatrices(model->Data, q0, t0, model->Mat + 1);
                    }
                }
                if (0)''',
                "                    iModelAnimMatrices(model->Data, q0, t0, model->Mat + 1);\n                }": '''                    iModelAnimMatrices(model->Data, q0, t0, model->Mat + 1);
                }''',
            }
            for old, new in anchors.items():
                if txt.count(old) != 1:
                    raise ValueError(f"Expected one simple-object LOD anchor: {old.strip()}")
                txt = txt.replace(old, new, 1)
            txt = '#include "psp_prop_lod.h"\n#include "psp_model_render2d.h"\n#include "psp_detail_profile.h"\n' + txt
    elif rel_posix == "src/SB/Game/zEntPickup.cpp":
        if "psp_pickup_cull" not in txt:
            txt = txt.replace("\r\n", "\n")
            pickup_anchors = {
                "            if (plist->p->pickupType == 1 && plist->p->pickupIndex == 1 &&\n"
                "                globals.player.Health >= globals.player.MaxHealth)\n"
                "            {":
                "            if (plist->p->pickupType == 1 && plist->p->pickupIndex == 1 &&\n"
                "                globals.player.Health >= globals.player.MaxHealth)\n"
                "            {\n"
                "                if ((psp_port_prop_render_flags(1) & PSP_PROP_CULL_SUBPIXEL) &&\n"
                "                    psp_pickup_cull(mat->pos.x - globals.camera.mat.pos.x,\n"
                "                                    mat->pos.y - globals.camera.mat.pos.y,\n"
                "                                    mat->pos.z - globals.camera.mat.pos.z,\n"
                "                                    plist->p->pickupType, plist->p->pickupIndex,\n"
                "                                    plist->state, plist->flyflags, true))\n"
                "                {\n"
                "                    psp_port_count_pickup_cull();\n"
                "                    continue;\n"
                "                }",
                "        if (plist->p->pickupType == PICKUP_TYPE_1 && plist->p->pickupIndex == PICKUP_UNDERWEAR &&\n"
                "            globals.player.Health >= globals.player.MaxHealth)\n"
                "        {\n"
                "            continue;\n"
                "        }":
                "        if (plist->p->pickupType == PICKUP_TYPE_1 && plist->p->pickupIndex == PICKUP_UNDERWEAR &&\n"
                "            globals.player.Health >= globals.player.MaxHealth)\n"
                "        {\n"
                "            continue;\n"
                "        }\n\n"
                "        if ((psp_port_prop_render_flags(1) & PSP_PROP_CULL_SUBPIXEL) && plist->p &&\n"
                "            psp_pickup_cull(plist->model->Mat->pos.x - globals.camera.mat.pos.x,\n"
                "                            plist->model->Mat->pos.y - globals.camera.mat.pos.y,\n"
                "                            plist->model->Mat->pos.z - globals.camera.mat.pos.z,\n"
                "                            plist->p->pickupType, plist->p->pickupIndex,\n"
                "                            plist->state, plist->flyflags, false))\n"
                "        {\n"
                "            psp_port_count_pickup_cull();\n"
                "            continue;\n"
                "        }",
            }
            for old, new in pickup_anchors.items():
                if txt.count(old) != 1:
                    raise ValueError(f"Expected one pickup culling anchor: {old[:60]}")
                txt = txt.replace(old, new, 1)
            txt = '#include "psp_prop_lod.h"\n#include "psp_update_lod.h"\n#include "psp_model_render2d.h"\n' + txt
        if "psp_pickup_skip_idle_update" not in txt:
            old_pvis = (
                "    if (!xEntIsVisible(ent) || (ent->model->Flags & 0x400))\n"
                "    {\n"
                "        return;\n"
                "    }"
            )
            new_pvis = (
                "    if (!xEntIsVisible(ent) || (ent->model->Flags & 0x400))\n"
                "    {\n"
                "        return;\n"
                "    }\n\n"
                "    if ((psp_port_prop_render_flags(1) & PSP_PROP_CULL_SUBPIXEL) && ent->p && ent->model && ent->model->Mat)\n"
                "    {\n"
                "        const RwV3d& mpos = ent->model->Mat->pos;\n"
                "        const bool full_hp = (ent->p->pickupType == PICKUP_TYPE_1 && ent->p->pickupIndex == PICKUP_UNDERWEAR &&\n"
                "                              globals.player.Health >= globals.player.MaxHealth);\n"
                "        const bool rculled = psp_pickup_cull(mpos.x - globals.camera.mat.pos.x,\n"
                "                                             mpos.y - globals.camera.mat.pos.y,\n"
                "                                             mpos.z - globals.camera.mat.pos.z,\n"
                "                                             ent->p->pickupType, ent->p->pickupIndex,\n"
                "                                             ent->state, ent->flyflags, full_hp);\n"
                "        const bool has_pm = (globals.player.ent.model && globals.player.ent.model->Mat);\n"
                "        const F32 px = has_pm ? globals.player.ent.model->Mat->pos.x : globals.camera.mat.pos.x;\n"
                "        const F32 py = has_pm ? globals.player.ent.model->Mat->pos.y : globals.camera.mat.pos.y;\n"
                "        const F32 pz = has_pm ? globals.player.ent.model->Mat->pos.z : globals.camera.mat.pos.z;\n"
                "        const bool sball = (gSpongeBall && ent->p->pickupType == PICKUP_TYPE_1 &&\n"
                "                            ent->p->pickupIndex == PICKUP_SPONGEBALL);\n"
                "        if (psp_pickup_skip_idle_update(mpos.x, mpos.y, mpos.z, px, py, pz,\n"
                "                                        rculled, ent->state, ent->followTarget != NULL,\n"
                "                                        ent->shake_timer, ent->flyflags, sball))\n"
                "        {\n"
                "            return;\n"
                "        }\n"
                "    }"
            )
            if txt.count(old_pvis) != 1:
                raise ValueError("Expected pickup visibility guard in zEntPickup.cpp")
            txt = txt.replace(old_pvis, new_pvis, 1)
        if "iModelCullPlusShadow(imodel, mat, &shadVec, &shadowResult))\n    {\n        return;\n    }" in txt:
            txt = txt.replace(
                "    if (iModelCullPlusShadow(imodel, mat, &shadVec, &shadowResult))\n    {\n        return;\n    }",
                "    (void)shadowResult;\n    (void)shadVec;\n    if (iModelCull(imodel, mat))\n    {\n        return;\n    }",
                1,
            )
        if "psp_pickup_anim_cull" not in txt:
            old_panim = (
                "        xQuat* q0 = (xQuat*)giAnimScratch;\n"
                "        xVec3* t0 = (xVec3*)(q0 + IANIM_MAXBONES);\n"
                "\n"
                "        iAnimEval(ent->anim, ent->animTime, 0, t0, q0);\n"
                "        iModelAnimMatrices(ent->model->Data, q0, t0, ent->model->Mat + 1);"
            )
            new_panim = (
                "        // psp_pickup_anim_cull: skip off-screen pickup bone eval (timer still advances)\n"
                "        if (ent->num_updates <= 2 ||\n"
                "            psp_gu_sphere_visible(ent->model->Mat->pos.x, ent->model->Mat->pos.y, ent->model->Mat->pos.z, 8.0f))\n"
                "        {\n"
                "            xQuat* q0 = (xQuat*)giAnimScratch;\n"
                "            xVec3* t0 = (xVec3*)(q0 + IANIM_MAXBONES);\n"
                "\n"
                "            iAnimEval(ent->anim, ent->animTime, 0, t0, q0);\n"
                "            iModelAnimMatrices(ent->model->Data, q0, t0, ent->model->Mat + 1);\n"
                "        }"
            )
            if txt.count(old_panim) != 1:
                raise ValueError("Expected pickup anim eval anchor in zEntPickup.cpp")
            txt = txt.replace(old_panim, new_panim, 1)
            old_paura = (
                "            pos.y += ai->yoffset;\n\n"
                "            xFXAuraAdd(ent, &pos, &ai->color, ai->size);\n"
                "        }"
            )
            new_paura = (
                "            pos.y += ai->yoffset;\n\n"
                "            if (psp_gu_sphere_visible(pos.x, pos.y, pos.z, ai->size * 0.75f + 4.0f))\n"
                "            {\n"
                "                xFXAuraAdd(ent, &pos, &ai->color, ai->size);\n"
                "            }\n"
                "        }"
            )
            if txt.count(old_paura) != 1:
                raise ValueError("Expected pickup xFXAuraAdd anchor in zEntPickup.cpp")
            txt = txt.replace(old_paura, new_paura, 1)
    elif rel_posix == "src/SB/Game/zDiscoFloor.cpp":
        txt_lf = txt.replace("\r\n", "\n")
        if "psp_disco_effects_early" not in txt_lf:
            anchor = "    while (floor != end_floor)\n    {\n        floor->flag.culled = floor->flag.culled || iModelSphereCull(&floor->bound);\n        floor++;\n    }\n\n    zRenderState(SDRS_DiscoFloorGlow);"
            if anchor in txt_lf:
                txt_lf = txt_lf.replace(
                    anchor,
                    "    // psp_disco_effects_early\n"
                    "    if (begin_floor == end_floor)\n    {\n        return;\n    }\n" + anchor,
                    1,
                )
            anchor_r = "    while (floor != end_floor)\n    {\n        floor->flag.culled = floor->flag.culled || iModelSphereCull(&floor->bound);\n        floor++;\n    }\n\n    xLightKit_Enable(&glow_light.kit, globals.currWorld);"
            if anchor_r in txt_lf:
                txt_lf = txt_lf.replace(
                    anchor_r,
                    "    if (begin_floor == end_floor)\n    {\n        return;\n    }\n" + anchor_r,
                    1,
                )
        if "psp_gu_disco_batch_begin" not in txt_lf:
            old_render_loop = (
                "    for (group = 0; group < 3; group++)\n"
                "    {\n"
                "        floor = begin_floor;\n\n"
                "        while (floor != end_floor)\n"
                "        {\n"
                "            if (!floor->flag.culled)\n"
                "            {\n"
                "                floor->render(group);\n"
                "            }\n\n"
                "            floor++;\n"
                "        }\n"
                "    }"
            )
            new_render_loop = (
                "    psp_gu_disco_batch_begin();\n"
                + old_render_loop
                + "\n    psp_gu_disco_batch_end();"
            )
            old_fx_loop = (
                "    for (group = 0; group < 3; group++)\n"
                "    {\n"
                "        floor = begin_floor;\n\n"
                "        while (floor != end_floor)\n"
                "        {\n"
                "            if (!floor->flag.culled && !floor->flag.glow_culled)\n"
                "            {\n"
                "                floor->effects_render(group);\n"
                "            }\n\n"
                "            floor++;\n"
                "        }\n"
                "    }"
            )
            new_fx_loop = (
                "    psp_gu_disco_batch_begin();\n"
                + old_fx_loop
                + "\n    psp_gu_disco_batch_end();"
            )
            old_tile_render = (
                "            if (!tile->culled)\n"
                "            {\n"
                "                render_model(tile->ent->model, tile->sphere);\n"
                "            }"
            )
            new_tile_render = (
                "            if (!tile->culled)\n"
                "            {\n"
                "                xModelInstance* psp_m = tile->ent->model;\n"
                "                if (!psp_gu_disco_batch_add(psp_m->Data, psp_m->Mat,\n"
                "                                            psp_m->Scale.x, psp_m->Scale.y, psp_m->Scale.z,\n"
                "                                            0.0f, tile->sphere.center.x, tile->sphere.center.y,\n"
                "                                            tile->sphere.center.z, tile->sphere.r, -1))\n"
                "                {\n"
                "                    render_model(psp_m, tile->sphere);\n"
                "                }\n"
                "            }"
            )
            old_fx_body = (
                "    for (S32 i = 0; i < 2; i++)\n"
                "    {\n"
                "        RpAtomic* atomic = NULL;\n"
                "        tile_data* tile = tiles[group];\n"
                "        tile_data* end_tile = tile + tiles_size;\n"
                "        alphaf = 255.0f * alpha + 0.5f;\n\n"
                "        while (tile != end_tile)\n"
                "        {\n"
                "            if (!tile->culled)\n"
                "            {\n"
                "                RpAtomic* a = tile->ent->model->Data;\n\n"
                "                if (atomic != a)\n"
                "                {\n"
                "                    if (atomic)\n"
                "                    {\n"
                "                        iModelResetMaterial(atomic);\n"
                "                    }\n\n"
                "                    iModelSetMaterialAlpha(a, alphaf);\n\n"
                "                    atomic = a;\n"
                "                }\n\n"
                "                render_model(tile->ent->model, tile->sphere, yoffset);\n"
                "            }\n\n"
                "            tile++;\n"
                "        }\n\n"
                "        if (atomic)\n"
                "        {\n"
                "            iModelResetMaterial(atomic);\n"
                "        }\n\n"
                "        alpha += dalpha;\n"
                "        yoffset += dyoffset;\n"
                "    }"
            )
            new_fx_body = (
                "    for (S32 i = 0; i < 2; i++)\n"
                "    {\n"
                "        alphaf = 255.0f * alpha + 0.5f;\n"
                "        S32 psp_alpha_i = (S32)alphaf;\n"
                "        if (psp_alpha_i > 255) psp_alpha_i = 255;\n"
                "        if (psp_alpha_i <= 0 || (i == 1 && psp_alpha_i < 24))\n"
                "        {\n"
                "            alpha += dalpha;\n"
                "            yoffset += dyoffset;\n"
                "            continue;\n"
                "        }\n"
                "        RpAtomic* atomic = NULL;\n"
                "        tile_data* tile = tiles[group];\n"
                "        tile_data* end_tile = tile + tiles_size;\n\n"
                "        while (tile != end_tile)\n"
                "        {\n"
                "            if (!tile->culled)\n"
                "            {\n"
                "                xModelInstance* psp_m = tile->ent->model;\n"
                "                if (psp_gu_disco_batch_add(psp_m->Data, psp_m->Mat,\n"
                "                                           psp_m->Scale.x, psp_m->Scale.y, psp_m->Scale.z,\n"
                "                                           yoffset, tile->sphere.center.x,\n"
                "                                           tile->sphere.center.y + yoffset,\n"
                "                                           tile->sphere.center.z, tile->sphere.r, psp_alpha_i))\n"
                "                {\n"
                "                    tile++;\n"
                "                    continue;\n"
                "                }\n"
                "                RpAtomic* a = psp_m->Data;\n\n"
                "                if (atomic != a)\n"
                "                {\n"
                "                    if (atomic)\n"
                "                    {\n"
                "                        iModelResetMaterial(atomic);\n"
                "                    }\n\n"
                "                    iModelSetMaterialAlpha(a, alphaf);\n\n"
                "                    atomic = a;\n"
                "                }\n\n"
                "                render_model(psp_m, tile->sphere, yoffset);\n"
                "            }\n\n"
                "            tile++;\n"
                "        }\n\n"
                "        if (atomic)\n"
                "        {\n"
                "            iModelResetMaterial(atomic);\n"
                "        }\n\n"
                "        alpha += dalpha;\n"
                "        yoffset += dyoffset;\n"
                "    }"
            )
            if (txt_lf.count(old_render_loop) != 1 or txt_lf.count(old_fx_loop) != 1 or
                    txt_lf.count(old_tile_render) != 1 or txt_lf.count(old_fx_body) != 1):
                raise ValueError("Expected zDiscoFloor.cpp batching anchors")
            txt_lf = txt_lf.replace(old_render_loop, new_render_loop, 1)
            txt_lf = txt_lf.replace(old_fx_loop, new_fx_loop, 1)
            txt_lf = txt_lf.replace(old_tile_render, new_tile_render, 1)
            txt_lf = txt_lf.replace(old_fx_body, new_fx_body, 1)
        txt = txt_lf
    elif rel_posix == "src/SB/Game/zNPCTypePrawn.cpp":
        txt_lf = txt.replace("\r\n", "\n")
        if "psp_prawn_rtt.h" not in txt_lf:
            old_inc = '#include "zNPCTypePrawn.h"'
            old_create = "    closeup.create(0x100, 0x100);"
            old_reset = "void zNPCPrawn::Reset()\n{\n    reset_sound();"
            old_destroy = "void zNPCPrawn::Destroy()\n{\n    zNPCCommon::Destroy();"
            old_closeup = (
                "void zNPCPrawn::render_closeup()\n"
                "{\n"
                "    if (this->closeups_used == 0)\n"
                "    {\n"
                "        return;\n"
                "    }"
            )
            if (txt_lf.count(old_inc) != 1 or txt_lf.count(old_create) != 1 or
                    txt_lf.count(old_reset) != 1 or txt_lf.count(old_destroy) != 1 or
                    txt_lf.count(old_closeup) != 1):
                raise ValueError("Expected zNPCTypePrawn.cpp RTT throttle anchors")
            txt_lf = txt_lf.replace(
                old_inc,
                '#include "zNPCTypePrawn.h"\n#include "psp_prawn_rtt.h"\n'
                'static PspPrawnRttThrottle s_psp_prawn_rtt = {};',
                1,
            )
            txt_lf = txt_lf.replace(old_create, "    closeup.create(0x80, 0x80);", 1)
            txt_lf = txt_lf.replace(
                old_reset,
                "void zNPCPrawn::Reset()\n{\n    s_psp_prawn_rtt.reset();\n    reset_sound();",
                1,
            )
            txt_lf = txt_lf.replace(
                old_destroy,
                "void zNPCPrawn::Destroy()\n{\n    s_psp_prawn_rtt.reset();\n    zNPCCommon::Destroy();",
                1,
            )
            txt_lf = txt_lf.replace(
                old_closeup,
                "void zNPCPrawn::render_closeup()\n"
                "{\n"
                "    if (this->closeups_used == 0)\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    bool psp_any_screen = false;\n"
                "    for (S32 psp_i = 0; psp_i < this->closeups_used; psp_i++)\n"
                "    {\n"
                "        const xVec3* psp_loc = this->closeup_loc[psp_i];\n"
                "        const F32 psp_cx = 0.25f * (psp_loc[0].x + psp_loc[1].x + psp_loc[2].x + psp_loc[3].x);\n"
                "        const F32 psp_cy = 0.25f * (psp_loc[0].y + psp_loc[1].y + psp_loc[2].y + psp_loc[3].y);\n"
                "        const F32 psp_cz = 0.25f * (psp_loc[0].z + psp_loc[1].z + psp_loc[2].z + psp_loc[3].z);\n"
                "        F32 psp_r2 = 0.0f;\n"
                "        for (S32 psp_k = 0; psp_k < 4; psp_k++)\n"
                "        {\n"
                "            const F32 dx = psp_loc[psp_k].x - psp_cx;\n"
                "            const F32 dy = psp_loc[psp_k].y - psp_cy;\n"
                "            const F32 dz = psp_loc[psp_k].z - psp_cz;\n"
                "            const F32 d2 = dx * dx + dy * dy + dz * dz;\n"
                "            if (d2 > psp_r2) psp_r2 = d2;\n"
                "        }\n"
                "        if (psp_gu_sphere_visible(psp_cx, psp_cy, psp_cz, xsqrt(psp_r2) + 1.0f))\n"
                "        {\n"
                "            psp_any_screen = true;\n"
                "            break;\n"
                "        }\n"
                "    }\n"
                "    const bool psp_vis = (this->model != NULL) && ((this->model->Flags & 1) != 0);\n"
                "    if (!s_psp_prawn_rtt.should_update(this->model, psp_vis, psp_any_screen))\n"
                "    {\n"
                "        return;\n"
                "    }",
                1,
            )
        txt = txt_lf
    elif rel_posix == "src/SB/Game/zRenderState.cpp":
        txt_lf = txt.replace("\r\n", "\n")
        if "psp_gu_is_draw_distance_active" not in txt_lf:
            old_rs = "    RwRenderStateSet(rwRENDERSTATETEXTUREFILTER, (void*)rwFILTERLINEAR);\n    iCameraSetFogRenderStates();"
            new_rs = (
                "    RwRenderStateSet(rwRENDERSTATETEXTUREFILTER, (void*)rwFILTERLINEAR);\n"
                "    iCameraSetFogRenderStates();\n"
                "    if (psp_gu_is_draw_distance_active())\n"
                "    {\n"
                "        RwRenderStateSet(rwRENDERSTATEFOGENABLE, (void*)TRUE);\n"
                "    }"
            )
            if txt_lf.count(old_rs) != 1:
                raise ValueError("Expected zRenderState.cpp iCameraSetFogRenderStates anchor")
            txt = txt_lf.replace(old_rs, new_rs, 1)
    elif rel_posix == "src/SB/Game/zActionLine.cpp":
        if "psp_any_line" not in txt and "void zActionLineRender()" in txt:
            txt = txt.replace(
                "void zActionLineRender()\n{\n    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, sActionLineRaster);",
                "void zActionLineRender()\n{\n    bool psp_any_line = false;\n"
                "    for (S32 i = 0; i < 8; i++)\n    {\n"
                "        if (sActionLine[i] && (sActionLine[i]->flags & 1)) { psp_any_line = true; break; }\n    }\n"
                "    if (!psp_any_line) return;\n"
                "    RwRenderStateSet(rwRENDERSTATETEXTURERASTER, sActionLineRaster);",
                1,
            )
    elif rel_posix == "src/SB/Core/x/xCollide.cpp":
        if "psp_rw_ensure_coll_bsp" not in txt:
            decl = (
                'extern "C" void psp_rw_ensure_coll_bsp(RpGeometry* geom);\n'
                'extern "C" void psp_rw_bump_anim_coll_epoch(void);\n'
            )
            txt_lf = txt.replace("\r\n", "\n")
            old_inc = '#include "rpworld.h"'
            if old_inc not in txt_lf:
                raise ValueError("Expected #include \"rpworld.h\" anchor in xCollide.cpp")
            txt_lf = txt_lf.replace(old_inc, old_inc + "\n" + decl, 1)
            old_sws = "    RpCollisionData* colldata = RpCollisionGeometryGetData(geom);"
            if old_sws not in txt_lf:
                raise ValueError("Expected xSweptSphereToModel colldata anchor in xCollide.cpp")
            txt_lf = txt_lf.replace(
                old_sws,
                "    psp_rw_ensure_coll_bsp(geom);\n" + old_sws,
                1,
            )
            old_anim = "    if (xModelAnimCollDirty(cm))\n    {\n        xModelAnimCollRefresh(cm);\n    }"
            if old_anim not in txt_lf:
                raise ValueError("Expected xModelAnimCollApply anchor in xCollide.cpp")
            txt_lf = txt_lf.replace(
                old_anim,
                "    if (xModelAnimCollDirty(cm))\n    {\n        psp_rw_bump_anim_coll_epoch();\n        xModelAnimCollRefresh(cm);\n    }",
                1,
            )
            txt = txt_lf
    elif rel_posix == "src/SB/Game/zNPCTypeKingJelly.cpp":
        # 1. Make King Jellyfish braking velocity decay framerate-independent (retail applies
        #    0.8f per 60-Hz frame, making stopping feel sluggish/inconsistent at 20..30 FPS).
        if "xpow(tweak.vel_decay, dt * 60.0f)" not in txt:
            if "        vel *= tweak.vel_decay;" not in txt:
                raise ValueError("Expected vel_decay anchor in zNPCTypeKingJelly.cpp")
            txt = txt.replace(
                "        vel *= tweak.vel_decay;",
                "        vel *= (tweak.vel_decay > 0.0f ? xpow(tweak.vel_decay, dt * 60.0f) : 0.0f);",
                1,
            )
        # 2. Prevent low-FPS particle death-spiral during shockwaves, tentacle zaps, and
        #    child-spawn bursts: retail spawn.spew.speed=4000 emits ~1333 xPar/sec across
        #    3 back-to-back cycles into unbounded PARSYS_KJ_SPAWN (maxPar=0), causing
        #    sustained 14..20 FPS drops in uloop+rbal when mini jellyfish spawn.
        if "if (total > 48) total = 48;" not in txt:
            old_ring_tot = "    S32 total = amount * dt * xurand() + 0.5f;"
            if old_ring_tot not in txt:
                raise ValueError("Expected generate_ring_particles total anchor in zNPCTypeKingJelly.cpp")
            txt = txt.replace(
                old_ring_tot,
                old_ring_tot
                + "\n    if (shock_ring_emitter && shock_ring_emitter->group && shock_ring_emitter->group->m_num_of_particles >= 160) return;"
                + "\n    if (total > 48) total = 48;",
                1,
            )
        if "tweak.thump.particles > 36.0f ? 36.0f : tweak.thump.particles" not in txt:
            old_thump = "    s.rate.val[0] = (1.0f / NPC_FRAME_TIME) * tweak.thump.particles;"
            if old_thump not in txt:
                raise ValueError("Expected generate_thump_particles rate anchor in zNPCTypeKingJelly.cpp")
            txt = txt.replace(
                old_thump,
                "    const F32 psp_thump_cap = tweak.thump.particles > 36.0f ? 36.0f : tweak.thump.particles;\n"
                "    s.rate.val[0] = (1.0f / NPC_FRAME_TIME) * psp_thump_cap;",
                1,
            )
        if "psp_spawn_cfg" not in txt:
            old_spawn_emit = "    xParEmitterEmitCustom(spawn_emitter, dt, &spawn_emitter_settings);"
            if old_spawn_emit not in txt:
                raise ValueError("Expected update_spawn_particles emit anchor in zNPCTypeKingJelly.cpp")
            txt = txt.replace(
                old_spawn_emit,
                "    if (spawn_emitter && spawn_emitter->group && spawn_emitter->group->m_num_of_particles >= 160) return;\n"
                "    xParEmitterCustomSettings psp_spawn_cfg = spawn_emitter_settings;\n"
                "    if (psp_spawn_cfg.rate.val[0] > 240.0f) psp_spawn_cfg.rate.val[0] = 240.0f;\n"
                "    xParEmitterEmitCustom(spawn_emitter, dt, &psp_spawn_cfg);",
                1,
            )
        if "if (total > 8) total = 8;" not in txt:
            old_zap_tot = "    S32 total = frac * (amount * dt) * xurand() + 0.5f;"
            if old_zap_tot not in txt:
                raise ValueError("Expected generate_zap_particles total anchor in zNPCTypeKingJelly.cpp")
            txt = txt.replace(
                old_zap_tot,
                old_zap_tot
                + "\n    if (zap_emitter && zap_emitter->group && zap_emitter->group->m_num_of_particles >= 120) return;"
                + "\n    if (total > 8) total = 8;",
                1,
            )
    elif rel_posix == "src/SB/Game/zLightning.cpp":
        if "psp_lightning_visible" not in txt and "void zLightningRender()" in txt:
            txt_lf = txt.replace("\r\n", "\n")
            old_func_step = (
                "    if (pstep < sLFuncMinPStep)\n"
                "    {\n"
                "        pstep = sLFuncMinPStep;\n"
                "    }"
            )
            if old_func_step not in txt_lf:
                raise ValueError("Expected zLightningFunc_Render pstep anchor")
            txt_lf = txt_lf.replace(
                "void zLightningFunc_Render(zLightning* l)\n{",
                "static S32 s_psp_vis_lightning_count = 0;\n\nvoid zLightningFunc_Render(zLightning* l)\n{",
                1,
            )
            txt_lf = txt_lf.replace(
                old_func_step,
                old_func_step
                + "\n    if (s_psp_vis_lightning_count >= 10 && pstep < (1.0f / 8.0f))\n"
                + "    {\n"
                + "        pstep = 1.0f / 8.0f;\n"
                + "    }",
                1,
            )
            old_func_second = (
                "    RwIm3DTransform(vert[1], nvert, (RwMatrix*)&g_I3,\n"
                "                    rwIM3D_VERTEXUV | rwIM3D_VERTEXXYZ | rwIM3D_VERTEXRGBA);\n"
                "    RwIm3DRenderPrimitive(rwPRIMTYPETRISTRIP);\n"
                "    RwIm3DEnd();"
            )
            if old_func_second not in txt_lf:
                raise ValueError("Expected zLightningFunc_Render second ribbon anchor")
            txt_lf = txt_lf.replace(
                old_func_second,
                "    if (s_psp_vis_lightning_count < 14)\n"
                "    {\n"
                "        RwIm3DTransform(vert[1], nvert, (RwMatrix*)&g_I3,\n"
                "                        rwIM3D_VERTEXUV | rwIM3D_VERTEXXYZ | rwIM3D_VERTEXRGBA);\n"
                "        RwIm3DRenderPrimitive(rwPRIMTYPETRISTRIP);\n"
                "        RwIm3DEnd();\n"
                "    }",
                1,
            )
            old_legacy_second = (
                "    render:\n"
                "        if (RwIm3DTransform(sStripVert, verts, NULL,\n"
                "                            rwIM3D_VERTEXUV | rwIM3D_VERTEXXYZ | rwIM3D_VERTEXRGBA))\n"
                "        {\n"
                "            RwIm3DRenderPrimitive(rwPRIMTYPETRISTRIP);\n"
                "            RwIm3DEnd();\n"
                "        }\n\n"
                "        alphaf = l->time_left / l->time_total;"
            )
            if old_legacy_second not in txt_lf:
                raise ValueError("Expected RenderLightning second pass anchor")
            txt_lf = txt_lf.replace(
                old_legacy_second,
                "    render:\n"
                "        if (RwIm3DTransform(sStripVert, verts, NULL,\n"
                "                            rwIM3D_VERTEXUV | rwIM3D_VERTEXXYZ | rwIM3D_VERTEXRGBA))\n"
                "        {\n"
                "            RwIm3DRenderPrimitive(rwPRIMTYPETRISTRIP);\n"
                "            RwIm3DEnd();\n"
                "        }\n"
                "        if (s_psp_vis_lightning_count >= 12)\n"
                "        {\n"
                "            return;\n"
                "        }\n\n"
                "        alphaf = l->time_left / l->time_total;",
                1,
            )
            helper_and_render = (
                "static bool psp_lightning_visible(const zLightning* l)\n"
                "{\n"
                "    if (l->type == LYT_TYPE_FUNC)\n"
                "    {\n"
                "        const F32 cx = 0.5f * (l->func.endPoint[0].x + l->func.endPoint[1].x);\n"
                "        const F32 cy = 0.5f * (l->func.endPoint[0].y + l->func.endPoint[1].y);\n"
                "        const F32 cz = 0.5f * (l->func.endPoint[0].z + l->func.endPoint[1].z);\n"
                "        const F32 r = 0.5f * l->func.length + (l->func.arc_height >= 0.0f ? l->func.arc_height : -l->func.arc_height) + "
                "(l->func.scale >= 0.0f ? l->func.scale : -l->func.scale) * 3.0f + (l->func.width >= 0.0f ? l->func.width : -l->func.width) * 2.0f + 1.0f;\n"
                "        return psp_gu_sphere_visible(cx, cy, cz, r) != 0;\n"
                "    }\n"
                "    S32 n = l->legacy.total_points;\n"
                "    if (n < 1) n = 1;\n"
                "    if (n > 16) n = 16;\n"
                "    F32 minx = l->legacy.point[0].x, maxx = minx;\n"
                "    F32 miny = l->legacy.point[0].y, maxy = miny;\n"
                "    F32 minz = l->legacy.point[0].z, maxz = minz;\n"
                "    F32 max_t = l->legacy.thickness[0] >= 0.0f ? l->legacy.thickness[0] : -l->legacy.thickness[0];\n"
                "    for (S32 j = 1; j < n; j++)\n"
                "    {\n"
                "        const xVec3& p = l->legacy.point[j];\n"
                "        if (p.x < minx) minx = p.x; else if (p.x > maxx) maxx = p.x;\n"
                "        if (p.y < miny) miny = p.y; else if (p.y > maxy) maxy = p.y;\n"
                "        if (p.z < minz) minz = p.z; else if (p.z > maxz) maxz = p.z;\n"
                "        F32 th = l->legacy.thickness[j] >= 0.0f ? l->legacy.thickness[j] : -l->legacy.thickness[j];\n"
                "        if (th > max_t) max_t = th;\n"
                "    }\n"
                "    const F32 ex = 0.5f * (maxx - minx), ey = 0.5f * (maxy - miny), ez = 0.5f * (maxz - minz);\n"
                "    return psp_gu_sphere_visible(minx + ex, miny + ey, minz + ez, ex + ey + ez + max_t + 2.0f) != 0;\n"
                "}\n\n"
                "void zLightningRender()\n"
                "{\n"
                "    zLightning* psp_vis[48];\n"
                "    S32 psp_vis_cnt = 0;\n"
                "    for (S32 i = 0; i < (S32)(sizeof(sLightning) / sizeof(zLightning*)); i++)\n"
                "    {\n"
                "        zLightning* l = sLightning[i];\n"
                "        if (l != NULL && (l->flags & 0x41) == 0x41 && psp_lightning_visible(l))\n"
                "        {\n"
                "            if (psp_vis_cnt < 48) psp_vis[psp_vis_cnt++] = l;\n"
                "        }\n"
                "    }\n"
                "    s_psp_vis_lightning_count = psp_vis_cnt;\n"
                "    if (psp_vis_cnt == 0) return;\n"
                "    if (sLightningRaster != NULL)\n"
                "    {\n"
                "        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, sLightningRaster);\n"
                "    }\n"
                "    RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)rwBLENDSRCALPHA);\n"
                "    RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)rwBLENDONE);\n"
                "    for (S32 i = 0; i < psp_vis_cnt; i++)\n"
                "    {\n"
                "        RenderLightning(psp_vis[i]);\n"
                "    }\n"
                "}"
            )
            old_render = (
                "void zLightningRender()\n"
                "{\n"
                "    if (sLightningRaster != NULL)\n"
                "    {\n"
                "        RwRenderStateSet(rwRENDERSTATETEXTURERASTER, sLightningRaster);\n"
                "    }\n"
                "    RwRenderStateSet(rwRENDERSTATESRCBLEND, (void*)rwBLENDSRCALPHA);\n"
                "    RwRenderStateSet(rwRENDERSTATEDESTBLEND, (void*)rwBLENDONE);\n"
                "    for (S32 i = 0; i < (S32)(sizeof(sLightning) / sizeof(zLightning*)); i++)\n"
                "    {\n"
                "        if (sLightning[i] != NULL && (sLightning[i]->flags & 0x41) == 0x41)\n"
                "        {\n"
                "            RenderLightning(sLightning[i]);\n"
                "        }\n"
                "    }\n"
                "}"
            )
            if old_render in txt_lf:
                txt = txt_lf.replace(old_render, helper_and_render, 1)
            else:
                raise ValueError("Expected zLightningRender block")
    elif rel_posix == "src/SB/Game/zNPCGlyph.cpp":
        txt_lf = txt.replace("\r\n", "\n")
        if "psp_any_glyph" not in txt_lf and "void zNPCCommon_Glyphs_RenderAll(" in txt_lf:
            txt_lf = txt_lf.replace(
                "    _SDRenderState old_rendstat = zRenderStateCurrent();",
                "    bool psp_any_glyph = false;\n"
                "    for (i = NPC_GLYPH_SHINYONE; i < NPC_GLYPH_NOMORE; i++)\n"
                "    {\n"
                "        if (g_cnt_activeGlyphs[i] > 0 && ((doOpaqueStuff != 0) == (zNPCGlyph_TypeIsOpaque((en_npcglyph)i) != 0)))\n"
                "        {\n"
                "            psp_any_glyph = true;\n"
                "            break;\n"
                "        }\n"
                "    }\n"
                "    if (!psp_any_glyph) return;\n"
                "    _SDRenderState old_rendstat = zRenderStateCurrent();",
                1,
            )
        # KF04.HOP omits fx_glyph_daze.dff so g_glyphs_dazed[*].mdl_glyph is NULL.
        # On GameCube low-mem NULL reads did not fault, but on PSP MIPS calling
        # zNPCRobot::SyncStunGlyph() -> glyf_stun->RotAddDelta(NULL) -> xModelGetFrame(NULL)
        # crashes the console immediately when Patrick Belly-Slams near a robot in KF04.
        old_rot = (
            "void NPCGlyph::RotAddDelta(xMat3x3* mat_rot)\n"
            "{\n"
            "    if (mat_rot == NULL)"
        )
        new_rot = (
            "void NPCGlyph::RotAddDelta(xMat3x3* mat_rot)\n"
            "{\n"
            "    if (mdl_glyph == NULL || mdl_glyph->Mat == NULL)\n"
            "    {\n"
            "        return;\n"
            "    }\n"
            "    if (mat_rot == NULL)"
        )
        if "if (mdl_glyph == NULL || mdl_glyph->Mat == NULL)" not in txt_lf:
            if old_rot not in txt_lf:
                raise ValueError("Expected NPCGlyph::RotAddDelta anchor in zNPCGlyph.cpp")
            txt_lf = txt_lf.replace(old_rot, new_rot, 1)
        old_pos = (
            "    if (mdl_glyph != NULL)\n"
            "    {\n"
            "        xVec3Copy((xVec3*)&mdl_glyph->Mat->pos, &pos_glyph);\n"
            "    }"
        )
        new_pos = (
            "    if (mdl_glyph != NULL && mdl_glyph->Mat != NULL)\n"
            "    {\n"
            "        xVec3Copy((xVec3*)&mdl_glyph->Mat->pos, &pos_glyph);\n"
            "    }"
        )
        if old_pos in txt_lf:
            txt_lf = txt_lf.replace(old_pos, new_pos, 1)
        old_rend = (
            "    xModelInstance* model = mdl_glyph;\n"
            "    if (model == NULL)\n"
            "    {\n"
            "        return;\n"
            "    }"
        )
        new_rend = (
            "    xModelInstance* model = mdl_glyph;\n"
            "    if (model == NULL || model->Mat == NULL)\n"
            "    {\n"
            "        return;\n"
            "    }"
        )
        if old_rend in txt_lf:
            txt_lf = txt_lf.replace(old_rend, new_rend, 1)
        txt = txt_lf
    elif rel_posix == "src/SB/Game/zNPCHazard.cpp":
        txt_lf = txt.replace("\r\n", "\n")
        # Guard xModelGetFrame(this->mdl_hazard) against missing hazard models on PSP MIPS.
        haz_repls = [
            (
                "void NPCHazard::TypData_RotMatSet(xMat3x3* mat)\n"
                "{\n"
                "    xMat3x3* frame = (xMat3x3*)xModelGetFrame(this->mdl_hazard);",
                "void NPCHazard::TypData_RotMatSet(xMat3x3* mat)\n"
                "{\n"
                "    if (this->mdl_hazard == NULL || this->mdl_hazard->Mat == NULL) return;\n"
                "    xMat3x3* frame = (xMat3x3*)xModelGetFrame(this->mdl_hazard);",
            ),
            (
                "void NPCHazard::TypData_RotMatApply(xMat3x3* mat)\n"
                "{\n"
                "    xMat3x3* frame = (xMat3x3*)xModelGetFrame(this->mdl_hazard);",
                "void NPCHazard::TypData_RotMatApply(xMat3x3* mat)\n"
                "{\n"
                "    if (this->mdl_hazard == NULL || this->mdl_hazard->Mat == NULL) return;\n"
                "    xMat3x3* frame = (xMat3x3*)xModelGetFrame(this->mdl_hazard);",
            ),
            (
                "    if (xVec3Length2(&dir_norm) > 0.0f)\n"
                "    {\n"
                "        xVec3Copy((xVec3*)&this->mdl_hazard->Mat->up, &dir_norm);",
                "    if (this->mdl_hazard != NULL && this->mdl_hazard->Mat != NULL && xVec3Length2(&dir_norm) > 0.0f)\n"
                "    {\n"
                "        xVec3Copy((xVec3*)&this->mdl_hazard->Mat->up, &dir_norm);",
            ),
        ]
        for old_h, new_h in haz_repls:
            if new_h not in txt_lf:
                if old_h not in txt_lf:
                    raise ValueError(f"Expected zNPCHazard anchor: {old_h[:60]}")
                txt_lf = txt_lf.replace(old_h, new_h)
        txt = txt_lf
    elif rel_posix == "src/SB/Game/zMenu.cpp":
        txt = txt.replace(
            "    return gGameMode != eGameMode_Game;",
            "    return (gGameMode != eGameMode_Game) && !psp_port_should_exit();",
            1,
        )
    elif rel_posix == "src/SB/Game/zGame.cpp":
        txt = re.sub(r"(?m)^char buffer\[16\];", "static char buffer[16];", txt)
        # Disable GC-only sHackSmoothedUpdate (absent on PS2 retail): on any frame > 100ms
        # it resets sTimeElapsed to 1/60s and averages 2 frames, causing boss & shockwave
        # motion to stutter/lurch during low-FPS spikes. The regular [1e-5, 0.1] clamp below
        # already keeps dt bounded smoothly.
        if "if (0 && sHackSmoothedUpdate)" not in txt:
            if "        if (sHackSmoothedUpdate)" not in txt:
                raise ValueError("Expected sHackSmoothedUpdate anchor in zGame.cpp")
            txt = txt.replace("        if (sHackSmoothedUpdate)", "        if (0 && sHackSmoothedUpdate)", 1)
        txt = txt.replace(
            "    gGameWhereAmI = eGameWhere_SetupEnd;",
            "    gGameWhereAmI = eGameWhere_SetupEnd;\n    psp_port_on_scene_loaded(globals.sceneCur ? globals.sceneCur->sceneID : 0);",
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopPadUpdate;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_pad", 0);\n        gGameWhereAmI = eGameWhere_LoopPadUpdate;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopSceneUpdate;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_scene_upd", 0);\n        psp_port_profile_phase(0);\n        gGameWhereAmI = eGameWhere_LoopSceneUpdate;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopPlayerUpdate;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_player_upd", 0);\n        psp_port_profile_phase(1);\n        gGameWhereAmI = eGameWhere_LoopPlayerUpdate;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopSoundUpdate;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_snd_hud", 0);\n        gGameWhereAmI = eGameWhere_LoopSoundUpdate;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopCameraUpdate;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_cam_upd", 0);\n        psp_port_profile_phase(2);\n        gGameWhereAmI = eGameWhere_LoopCameraUpdate;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopCameraBegin;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_cam_begin", 0);\n        gGameWhereAmI = eGameWhere_LoopCameraBegin;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopSceneRender;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_scene_render", 0);\n        psp_port_profile_phase(3);\n        gGameWhereAmI = eGameWhere_LoopSceneRender;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopCameraEnd;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_cam_end", 0);\n        gGameWhereAmI = eGameWhere_LoopCameraEnd;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopCameraShowRaster;",
            '        if (gFrameCount == 0) psp_port_scene_checkpoint("f0_show_raster", 0);\n        psp_port_profile_phase(4);\n        gGameWhereAmI = eGameWhere_LoopCameraShowRaster;',
            1,
        )
        txt = txt.replace(
            "        gGameWhereAmI = eGameWhere_LoopContinue;",
            '        if (gFrameCount <= 1) psp_port_scene_checkpoint("f0_loop_continue", gFrameCount);\n        psp_port_profile_phase(5);\n        gGameWhereAmI = eGameWhere_LoopContinue;',
            1,
        )
        txt = txt.replace(
            "static S32 zGameLoopContinue()\r\n{\r\n",
            "static S32 zGameLoopContinue()\r\n{\r\n    if (psp_port_on_game_frame()) return 0;\r\n",
            1,
        ).replace(
            "static S32 zGameLoopContinue()\n{\n",
            "static S32 zGameLoopContinue()\n{\n    if (psp_port_on_game_frame()) return 0;\n",
            1,
        ).replace(
            "            zSaveLoad_SaveLoop();",
            "            zSaveLoad_SaveLoop();\n            if (psp_port_should_exit()) return 0;",
            1,
        )
    elif rel_posix == "src/SB/Game/zEntCruiseBubble.cpp":
        if "psp_quick_menu_rocket_y_invert" not in txt:
            txt = txt.replace("\r\n", "\n")
            old_inc = '#include "zEntCruiseBubble.h"'
            new_inc = '#include "zEntCruiseBubble.h"\nextern "C" int psp_quick_menu_rocket_y_invert(void);'
            old_ydelta = "            F32 ydelta = -tweak->missle.fly.turn.ydelta;"
            new_ydelta = (
                "            F32 ydelta = psp_quick_menu_rocket_y_invert()\n"
                "                             ? -tweak->missle.fly.turn.ydelta\n"
                "                             : tweak->missle.fly.turn.ydelta;"
            )
            if old_inc not in txt or old_ydelta not in txt:
                raise ValueError("Expected zEntCruiseBubble.cpp rocket Y-inversion anchors")
            txt = txt.replace(old_inc, new_inc, 1).replace(old_ydelta, new_ydelta, 1)
    elif rel_posix == "src/SB/Game/zEntTrigger.cpp":
        if "psp_has_ent_link" not in txt:
            txt = txt.replace("\r\n", "\n")
            old_trig = (
                "        ent->link = NULL;\n"
                "    }\n\n"
                "    ent->entered = 0;"
            )
            new_trig = (
                "        ent->link = NULL;\n"
                "    }\n\n"
                "    ent->entered = 0;\n\n"
                "    {\n"
                "        bool psp_has_ent_link = false;\n"
                "        for (U32 li = 0; li < ent->linkCount; li++)\n"
                "        {\n"
                "            if (ent->link[li].chkAssetID &&\n"
                "                ent->link[li].srcEvent >= eEventEnterEntity &&\n"
                "                ent->link[li].srcEvent <= eEventExitEntityFLAG)\n"
                "            {\n"
                "                psp_has_ent_link = true;\n"
                "                break;\n"
                "            }\n"
                "        }\n"
                "        if (!psp_has_ent_link)\n"
                "        {\n"
                "            ent->update = NULL;\n"
                "        }\n"
                "    }"
            )
            if txt.count(old_trig) != 1:
                raise ValueError("Expected zEntTriggerInit anchor in zEntTrigger.cpp")
            txt = txt.replace(old_trig, new_trig, 1)
    elif rel_posix == "src/SB/Game/zScene.cpp":
        txt = txt.replace("\r\n", "\n")
        if "psp_base_needs_update_slot" not in txt and "if (BaseTypeNeedsUpdate(s->base[i]->baseType))" in txt:
            old_need = "if (BaseTypeNeedsUpdate(s->base[i]->baseType))"
            new_need = (
                "if (BaseTypeNeedsUpdate(s->base[i]->baseType) && "
                "s->base[i]->baseType != eBaseTypeUIFont && "
                "!(s->base[i]->baseType == eBaseTypeTrigger && ((xEnt*)s->base[i])->update == NULL) /* psp_base_needs_update_slot */)"
            )
            if txt.count(old_need) != 2:
                raise ValueError("Expected two BaseTypeNeedsUpdate anchors in zScene.cpp")
            txt = txt.replace(old_need, new_need)
        if "s_psp_uifont_btn_dirty" not in txt and "if (s->baseCount[eBaseTypeUIFont])" in txt:
            txt = txt.replace(
                "    if (s->baseCount[eBaseTypeUIFont])\n"
                "    {\n"
                "        zUIFont* ui = (zUIFont*)s->baseList[eBaseTypeUIFont];\n"
                "\n"
                "        for (i = 0; i < s->baseCount[eBaseTypeUIFont]; i++)\n"
                "        {\n"
                "            zUIFont_PreUpdate(&ui[i], s, elapsedSec);\n"
                "        }\n"
                "    }",
                "    static U8 s_psp_uifont_btn_dirty = 1;\n"
                "    static zScene* s_psp_uifont_scene = NULL;\n"
                "    if (s != s_psp_uifont_scene)\n"
                "    {\n"
                "        s_psp_uifont_scene = s;\n"
                "        s_psp_uifont_btn_dirty = 1;\n"
                "    }\n"
                "    U32 psp_uifont_any_btn = 0;\n"
                "    const U8 psp_uifont_active = ((globals.pad0 && globals.pad0->pressed) || !globals.firstStartPressed) ? 1 : 0;\n"
                "    if (s->baseCount[eBaseTypeUIFont] && (psp_uifont_active || s_psp_uifont_btn_dirty))\n"
                "    {\n"
                "        zUIFont* ui = (zUIFont*)s->baseList[eBaseTypeUIFont];\n"
                "\n"
                "        for (i = 0; i < s->baseCount[eBaseTypeUIFont]; i++)\n"
                "        {\n"
                "            if (ui[i].uiButton || ((ui[i].uiFlags & 0x8) && (ui[i].uiFlags & 0x3)))\n"
                "            {\n"
                "                zUIFont_PreUpdate(&ui[i], s, elapsedSec);\n"
                "                psp_uifont_any_btn |= ui[i].uiButton;\n"
                "            }\n"
                "        }\n"
                "        s_psp_uifont_btn_dirty = (psp_uifont_any_btn != 0) ? 1 : 0;\n"
                "    }",
                1,
            )
        if "psp_port_npc_update_mode" not in txt and "case eBaseTypeNPC:" in txt:
            old_npc_case = (
                "            case eBaseTypeEGenerator:\n"
                "            case eBaseTypeNPC:\n"
                "            case eBaseTypeBoulder:\n"
                "            case eBaseTypeTeleportBox:\n"
                "            {\n"
                "                if (((xEnt*)b[i])->update && !isPaused)\n"
                "                {\n"
                "                    ((xEnt*)b[i])->update((xEnt*)b[i], s, elapsedSec);\n"
                "                }\n"
                "                break;\n"
                "            }"
            )
            new_npc_case = (
                "            case eBaseTypeEGenerator:\n"
                "            case eBaseTypeBoulder:\n"
                "            case eBaseTypeTeleportBox:\n"
                "            {\n"
                "                if (((xEnt*)b[i])->update && !isPaused)\n"
                "                {\n"
                "                    ((xEnt*)b[i])->update((xEnt*)b[i], s, elapsedSec);\n"
                "                }\n"
                "                break;\n"
                "            }\n"
                "            case eBaseTypeNPC:\n"
                "            {\n"
                "                xEnt* nent = (xEnt*)b[i];\n"
                "                if (nent->update && !isPaused)\n"
                "                {\n"
                "                    int nmode = 0;\n"
                "                    const bool psp_npc_falling =\n"
                "                        nent->frame != NULL &&\n"
                "                        psp_npc_is_vertically_moving(nent->frame->vel.y, nent->frame->oldvel.y);\n"
                "                    extern S32 zcam_fly;\n"
                "                    if (nent->model && nent->model->Mat && !globals.cmgr &&\n"
                "                        !zcam_fly && !psp_is_boss_scene_id(s->sceneID) &&\n"
                "                        !psp_npc_falling &&\n"
                "                        globals.player.ent.model && globals.player.ent.model->Mat &&\n"
                "                        psp_port_prop_render_flags(1) != 0)\n"
                "                    {\n"
                "                        const RwV3d& ppos = globals.player.ent.model->Mat->pos;\n"
                "                        const RwV3d& npos = nent->model->Mat->pos;\n"
                "                        const F32 nrad = nent->model->Data ? nent->model->Data->boundingSphere.radius : 2.0f;\n"
                "                        nmode = psp_port_npc_update_mode(npos.x, npos.y, npos.z, nrad,\n"
                "                                                         ppos.x, ppos.y, ppos.z,\n"
                "                                                         nent->id, (unsigned)nent->num_updates,\n"
                "                                                         nent->isCulled ? 1 : 0, elapsedSec);\n"
                "                    }\n"
                "                    if (nmode != 1)\n"
                "                    {\n"
                "                        F32 ndt = elapsedSec;\n"
                "                        if (nmode == 2)\n"
                "                        {\n"
                "                            ndt = elapsedSec * 2.0f;\n"
                "                            if (ndt > 0.06666667f) ndt = 0.06666667f;\n"
                "                        }\n"
                "                        else if (nmode == 4)\n"
                "                        {\n"
                "                            ndt = elapsedSec * 4.0f;\n"
                "                            if (ndt > 0.06666667f) ndt = 0.06666667f;\n"
                "                        }\n"
                "                        nent->update(nent, s, ndt);\n"
                "                    }\n"
                "                    else if (nent->model && nent->model->Mat && nent->model->BoneCount > 1)\n"
                "                    {\n"
                "                        psp_port_note_anim_skip_hier(nent->model->Mat + 1);\n"
                "                    }\n"
                "                }\n"
                "                break;\n"
                "            }"
            )
            if txt.count(old_npc_case) != 1:
                raise ValueError("Expected eBaseTypeNPC case anchor in zScene.cpp")
            txt = txt.replace(old_npc_case, new_npc_case, 1)
        if "psp_detail_profile.h" not in txt and '#include "zScene.h"' in txt:
            txt = txt.replace('#include "zScene.h"', '#include "zScene.h"\n#include "psp_detail_profile.h"\n#include "psp_update_lod.h"\n#include "xNPCBasic.h"\n#include "psp_model_render2d.h"', 1)
            txt = txt.replace(
                "    for (i = 0; i < s->num_update_base; i++)\n    {\n        if (!(b[i]->baseFlags & 0x40))\n        {\n            switch (b[i]->baseType)",
                "    for (i = 0; i < s->num_update_base; i++)\n    {\n        if (!(b[i]->baseFlags & 0x40))\n        {\n            uint64_t dp_u0 = g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL;\n            switch (b[i]->baseType)",
                1,
            )
            txt = txt.replace(
                "            case eBaseTypeCameraFly:\n            {\n                if (!isPaused)\n                {\n                    zCameraFly_Update(b[i], s, elapsedSec);\n                }\n                break;\n            }\n            }\n        }\n    }",
                "            case eBaseTypeCameraFly:\n            {\n                if (!isPaused)\n                {\n                    zCameraFly_Update(b[i], s, elapsedSec);\n                }\n                break;\n            }\n            }\n"
                "            if (dp_u0)\n"
                "            {\n"
                "                int u_slot = PSP_DP_UL_OTHER, u_cnt = PSP_DC_UL_OTHER;\n"
                "                switch (b[i]->baseType)\n"
                "                {\n"
                "                case eBaseTypeUIFont: u_slot = PSP_DP_UL_UIFONT; u_cnt = PSP_DC_UL_UIFONT; break;\n"
                "                case eBaseTypeNPC: u_slot = PSP_DP_UL_NPC; u_cnt = PSP_DC_UL_NPC; break;\n"
                "                case eBaseTypePlatform: case eBaseTypeDynamic: case eBaseTypeBoulder:\n"
                "                case eBaseTypePendulum: case eBaseTypeHangable: case eBaseTypeButton:\n"
                "                case eBaseTypeDestructObj: case eBaseTypeEGenerator: case eBaseTypeDoor:\n"
                "                case eBaseTypeZipLine: u_slot = PSP_DP_UL_PLTDYN; u_cnt = PSP_DC_UL_PLTDYN; break;\n"
                "                case eBaseTypePickup: case eBaseTypeTrigger: case eBaseTypeItem:\n"
                "                case eBaseTypeSavePoint: case eBaseTypeTeleportBox: u_slot = PSP_DP_UL_PKTRIG; u_cnt = PSP_DC_UL_PKTRIG; break;\n"
                "                case eBaseTypeParticleEmitter: case eBaseTypeParticleSystem: u_slot = PSP_DP_UL_PAR; u_cnt = PSP_DC_UL_PAR; break;\n"
                "                default: break;\n"
                "                }\n"
                "                psp_dp_add_us(u_slot, dp_u0);\n"
                "                psp_dp_inc(u_cnt);\n"
                "            }\n"
                "        }\n    }\n"
                "    if (psp_uifont_any_btn && s->baseCount[eBaseTypeUIFont])\n"
                "    {\n"
                "        zUIFont* ui = (zUIFont*)s->baseList[eBaseTypeUIFont];\n"
                "        for (i = 0; i < s->baseCount[eBaseTypeUIFont]; i++)\n"
                "        {\n"
                "            if (!(ui[i].baseFlags & 0x40) && ui[i].uiButton && ui[i].update)\n"
                "            {\n"
                "                uint64_t dp_uf0 = g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL;\n"
                "                ui[i].update(&ui[i], s, elapsedSec);\n"
                "                if (dp_uf0)\n"
                "                {\n"
                "                    psp_dp_add_us(PSP_DP_UL_UIFONT, dp_uf0);\n"
                "                    psp_dp_inc(PSP_DC_UL_UIFONT);\n"
                "                }\n"
                "            }\n"
                "        }\n"
                "    }",
                1,
            )
            txt = txt.replace(
                "    z_disco_floor::effects_render_all();",
                "    { PspDetailScope dp_fx(PSP_DP_RB_FX);\n    z_disco_floor::effects_render_all();",
                1,
            )
            txt = txt.replace(
                "    xFXAuraRender();\n\n    zRenderState(SDRS_Particles);",
                "    xFXAuraRender();\n    }\n\n    zRenderState(SDRS_Particles);",
                1,
            )
            txt = txt.replace(
                "    zParSys* psys = (zParSys*)s->baseList[eBaseTypeParticleSystem];",
                "    { PspDetailScope dp_ps(PSP_DP_RB_PARSYS);\n    zParSys* psys = (zParSys*)s->baseList[eBaseTypeParticleSystem];",
                1,
            )
            txt = txt.replace(
                "    xLightKit_Enable(NULL, globals.currWorld);\n\n    zRenderState(SDRS_NPCVisual);",
                "    xLightKit_Enable(NULL, globals.currWorld);\n    }\n\n    zRenderState(SDRS_NPCVisual);\n    { PspDetailScope dp_npc(PSP_DP_RB_NPC);",
                1,
            )
            txt = txt.replace(
                "    zRenderState(SDRS_AlphaModels);\n    xParMgrRender();",
                "    }\n\n    zRenderState(SDRS_AlphaModels);\n    { PspDetailScope dp_pt(PSP_DP_RB_PTANK);\n    xParMgrRender();",
                1,
            )
            txt = txt.replace(
                "    xDecalRender();\n}",
                "    xDecalRender();\n    }\n}",
                1,
            )
            txt = txt.replace(
                "    xScrFxRender(globals.camera.lo_cam);",
                "    { PspDetailScope dp_scrfx(PSP_DP_RP_SCRFX); xScrFxRender(globals.camera.lo_cam); }",
                1,
            )
            txt = txt.replace(
                "static void zSceneRenderPostFX()\n{",
                "static void zSceneRenderPostFX()\n{\n    uint64_t dp_rp_t0 = g_psp_detail_prof_active ? psp_dp_now_us() : 0ULL;",
                1,
            )
            txt = txt.replace(
                "    zRenderState(SDRS_Font);\n    ztextbox::render_all();",
                "    if (dp_rp_t0) psp_dp_add_us(PSP_DP_RP_SCRFX, dp_rp_t0);\n"
                "    { PspDetailScope dp_txt(PSP_DP_RP_TEXT);\n    zRenderState(SDRS_Font);\n    ztextbox::render_all();",
                1,
            )
            txt = txt.replace(
                "    xDrawBegin();\n\n    RwCameraEndUpdate(globals.camera.lo_cam);",
                "    xDrawBegin();\n    }\n\n    { PspDetailScope dp_zc(PSP_DP_RP_ZCLEAR);\n    RwCameraEndUpdate(globals.camera.lo_cam);",
                1,
            )
            txt = txt.replace(
                "    RwCameraBeginUpdate(globals.camera.lo_cam);\n\n    zUIRenderAll();",
                "    RwCameraBeginUpdate(globals.camera.lo_cam);\n    }\n\n    eGameMode mode = zGameModeGet();\n    { PspDetailScope dp_ui(PSP_DP_RP_ZUI);\n    zUIRenderAll();",
                1,
            )
            txt = txt.replace(
                "    eGameMode mode = zGameModeGet();\n\n    if (mode != eGameMode_Game && mode != eGameMode_Stall)",
                "    if (mode != eGameMode_Game && mode != eGameMode_Stall)",
                1,
            )
            txt = txt.replace(
                "    switch (mode)",
                "    }\n    switch (mode)",
                1,
            )
            txt = txt.replace(
                "        zRenderState(SDRS_HUD);\n        zhud::render();",
                "        PspDetailScope dp_hud(PSP_DP_RP_ZHUD);\n        zRenderState(SDRS_HUD);\n        zhud::render();",
                1,
            )
            txt = txt.replace(
                "    }\n\n    xParMgrRender();",
                "    }\n\n    PspDetailScope dp_rest(PSP_DP_RP_REST);\n    xParMgrRender();",
                1,
            )
        txt = txt.replace(
            "    if (!forceSameScene && nextSceneID == globals.sceneCur->sceneID)",
            "    if (nextSceneID != globals.sceneCur->sceneID && !psp_port_has_scene(nextSceneID))\n"
            "    {\n"
            "        globals.sceneCur->pendingPortal = NULL;\n"
            "        gLevelChanged = 0;\n"
            "        return;\n"
            "    }\n"
            "    if (!forceSameScene && nextSceneID == globals.sceneCur->sceneID)",
            1,
        )
        txt = txt.replace(
            "    zEntPlayer_LoadSounds();",
            '    zEntPlayer_LoadSounds();\n    psp_port_scene_checkpoint("after_player_sounds", 0);',
            1,
        )
        txt = txt.replace(
            "    xSTSwitchScene(theSceneID, NULL, NULL);",
            '    xSTSwitchScene(theSceneID, NULL, NULL);\n    psp_port_scene_checkpoint("after_switch_scene", 0);',
            1,
        )
        txt = txt.replace(
            "    xModelBucket_Init();",
            '    xModelBucket_Init();\n    psp_port_scene_checkpoint("after_model_bucket", 0);',
            1,
        )
        txt = txt.replace(
            "    zGooInit(24);",
            '    zGooInit(24);\n    psp_port_scene_checkpoint("after_scene_prepare", 0);',
            1,
        )
        txt = txt.replace(
            '    zGameScreenTransitionUpdate(100.0f, "...initializing scene - base types\\n");',
            '    zGameScreenTransitionUpdate(100.0f, "...initializing scene - base types\\n");\n    psp_port_scene_checkpoint("after_transition_100", 0);',
            1,
        )
        txt = txt.replace(
            "        if (sInitTable[i].func)",
            "        if (s->baseCount[sInitTable[i].baseType] > 0) psp_port_scene_checkpoint(sInitTable[i].name, s->baseCount[sInitTable[i].baseType]);\n        if (sInitTable[i].func)",
            1,
        )
        txt = txt.replace(
            "    init_dynamic_types(*s, base_idx);",
            '    psp_port_scene_checkpoint("before_dynamic_types", base_idx);\n    init_dynamic_types(*s, base_idx);\n    psp_port_scene_checkpoint("after_dynamic_types", s->num_base);',
            1,
        )
        txt = txt.replace(
            "    iSndSuspendCD(0);",
            '    psp_port_scene_checkpoint("zSceneInit_end", s->num_base);\n    iSndSuspendCD(0);',
            1,
        )
        txt = txt.replace(
            "    gUIMgr.PreUpdate(s, elapsedSec);",
            '    static int s_su_f0 = 1;\n    if (s_su_f0) psp_port_scene_checkpoint("su_pre_ui", 0);\n    gUIMgr.PreUpdate(s, elapsedSec);',
            1,
        )
        txt = txt.replace(
            "        zNPCMgr_sceneTimestep(s, elapsedSec);",
            '        if (s_su_f0) psp_port_scene_checkpoint("su_npc_ts", 0);\n        psp_port_profile_sub(0);\n        zNPCMgr_sceneTimestep(s, elapsedSec);\n        psp_port_profile_sub(1);',
            1,
        )
        txt = txt.replace(
            "    ztextbox::update_all(*s, elapsedSec);",
            '    if (s_su_f0) psp_port_scene_checkpoint("su_boxes", 0);\n    ztextbox::update_all(*s, elapsedSec);',
            1,
        )
        txt = txt.replace(
            "    xUpdateCull_Update(globals.updateMgr, sSuddenMove ? 100 : 5);",
            '    if (s_su_f0) psp_port_scene_checkpoint("su_cull", 0);\n    xUpdateCull_Update(globals.updateMgr, sSuddenMove ? 100 : 5);\n    psp_port_profile_sub(2);\n    if (s_su_f0) psp_port_scene_checkpoint("su_loop_start", s->num_update_base);',
            1,
        )
        txt = txt.replace(
            "        zEntSimpleObj_MgrCustomUpdate(s, elapsedSec);",
            '        psp_port_profile_sub(3);\n        if (s_su_f0) psp_port_scene_checkpoint("su_post_simp", 0);\n        zEntSimpleObj_MgrCustomUpdate(s, elapsedSec);\n        psp_port_profile_sub(4);',
            1,
        )
        if "psp_port_world_render_begin();" not in txt:
            txt = txt.replace("    zEnvRender(s->env);", "    psp_port_world_render_begin();\n    zEnvRender(s->env);", 1)
        if "psp_port_sky_projection(1);" not in txt:
            txt = txt.replace("    xSkyDome_Render();",
                              "    psp_port_sky_projection(1);\n    xSkyDome_Render();\n"
                              "    psp_port_sky_projection(0);", 1)
        txt = txt.replace(
            "    zEnvRender(s->env);",
            "    psp_port_profile_sub(8);\n    zEnvRender(s->env);\n    psp_port_profile_sub(9);",
            1,
        )
        txt = txt.replace(
            "    zEntSimpleObj_MgrCustomRender();",
            "    zEntSimpleObj_MgrCustomRender();\n    psp_port_profile_sub(10);",
            1,
        )
        if "void zSceneRender()" in txt and "if (ent->lightKit != gLastLightKit)" not in txt:
            old_lk = "                xLightKit_Enable(ent->lightKit, globals.currWorld);\n                ent->render(ent);"
            new_lk = (
                "                if (ent->lightKit != gLastLightKit)\n"
                "                {\n"
                "                    xLightKit_Enable(ent->lightKit, globals.currWorld);\n"
                "                }\n"
                "                ent->render(ent);"
            )
            if old_lk not in txt:
                raise ValueError("Expected zSceneRender rents xLightKit_Enable anchor")
            txt = txt.replace(old_lk, new_lk, 1)
        txt = txt.replace(
            "    xModelBucket_RenderOpaque();",
            "    psp_port_profile_sub(11);\n    xModelBucket_RenderOpaque();\n    psp_port_profile_sub(12);",
            1,
        )
        txt = txt.replace(
            "    xShadowSimple_Render();",
            "    xShadowSimple_Render();\n    psp_port_profile_sub(13);",
            1,
        )
        txt = txt.replace(
            "    xDecalRender();",
            "    xDecalRender();\n    psp_port_profile_sub(14);",
            1,
        )
        txt = txt.replace(
            "    xModelBucket_RenderAlpha();",
            "    psp_port_profile_sub(16);\n    xModelBucket_RenderAlpha();\n    psp_port_profile_sub(17);",
            1,
        )
        if "psp_port_profile_hide_alpha_bucket()" not in txt:
            txt = txt.replace(
                "    xModelBucket_RenderAlphaLayer(31);",
                "    if (!psp_port_profile_hide_alpha_bucket()) xModelBucket_RenderAlphaLayer(31);",
                1,
            )
        if "psp_port_world_render_end();" not in txt and "void zSceneRender()\n{\n    zSceneRenderPreFX();" in txt:
            txt = txt.replace(
                "void zSceneRender()\n{\n    zSceneRenderPreFX();\n    { PspDetailScope dp_scrfx(PSP_DP_RP_SCRFX); xScrFxRender(globals.camera.lo_cam); }\n    zSceneRenderPostFX();",
                "void zSceneRender()\n{\n"
                "    if (zGameModeGet() == eGameMode_Pause &&\n"
                "        psp_gu_pause_cache_try_blit(globals.sceneCur, (const float*)&globals.camera.mat, psp_quick_menu_is_open()))\n"
                "    {\n"
                "        psp_port_world_render_end();\n"
                "        zSceneRenderPostFX();\n"
                "        psp_port_profile_sub(15);\n"
                "        return;\n"
                "    }\n"
                "    const int psp_pause_cap = (zGameModeGet() == eGameMode_Pause && !psp_quick_menu_is_open()) ? 1 : 0;\n"
                "    if (!psp_pause_cap) psp_gu_pause_cache_release();\n"
                "    zSceneRenderPreFX();\n"
                "    psp_port_world_render_end();\n"
                "    { PspDetailScope dp_scrfx(PSP_DP_RP_SCRFX); xScrFxRender(globals.camera.lo_cam); }\n"
                "    if (psp_pause_cap)\n"
                "        psp_gu_pause_cache_capture(globals.sceneCur, (const float*)&globals.camera.mat);\n"
                "    zSceneRenderPostFX();\n"
                "    psp_port_profile_sub(15);",
                1,
            )
            if "psp_port_world_render_end();" not in txt:
                raise ValueError("Expected zSceneRender pause-cache anchor")
        txt = txt.replace(
            "        zActionLineUpdate(elapsedSec);",
            '        if (s_su_f0) psp_port_scene_checkpoint("su_post_fx", 0);\n        zActionLineUpdate(elapsedSec);',
            1,
        )
        txt = txt.replace(
            "        xClimateUpdate(&gClimate, elapsedSec);",
            "        xClimateUpdate(&gClimate, elapsedSec);\n        psp_port_profile_sub(5);",
            1,
        )
        txt = txt.replace(
            "        zFXUpdate(elapsedSec);",
            "        zFXUpdate(elapsedSec);\n        psp_port_profile_sub(6);",
            1,
        )
        txt = txt.replace(
            "        zLOD_Update(sSuddenMove ? 100 : 5);",
            '        zLOD_Update(sSuddenMove ? 100 : 5);\n        if (s_su_f0) { psp_port_scene_checkpoint("su_end", 0); s_su_f0 = 0; }',
            1,
        )
        txt = txt.replace(
            "        zParPTankUpdate(elapsedSec);",
            "        zParPTankUpdate(elapsedSec);\n        psp_port_profile_sub(7);",
            1,
        )
    elif rel_posix == "src/SB/Core/x/xCamera.cpp":
        if "/* psp_hoist_icamera_update_pos */" not in txt:
            txt = txt.replace("\r\n", "\n")
            old_cam = (
                "    last_dt = dt;\n\n"
                "    iCameraUpdatePos(cam->lo_cam, &cam->mat);\n"
                "}\n\n"
                "void xCameraUpdate(xCamera* cam, F32 dt)\n"
                "{\n"
                "    S32 i;\n"
                "    S32 num_updates;\n"
                "    F32 sdt;\n\n"
                "    num_updates = std::ceilf(144.0f * dt);\n\n"
                "    sdt = dt / num_updates;\n\n"
                "    for (i = 0; i < num_updates; i++)\n"
                "    {\n"
                "        sCamCollis = (i == num_updates - 1);\n\n"
                "        _xCameraUpdate(cam, sdt);\n"
                "    }\n"
                "}"
            )
            new_cam = (
                "    last_dt = dt;\n"
                "}\n\n"
                "void xCameraUpdate(xCamera* cam, F32 dt)\n"
                "{\n"
                "    S32 i;\n"
                "    S32 num_updates;\n"
                "    F32 sdt;\n\n"
                "    num_updates = std::ceilf(144.0f * dt);\n\n"
                "    sdt = dt / num_updates;\n\n"
                "    for (i = 0; i < num_updates; i++)\n"
                "    {\n"
                "        sCamCollis = (i == num_updates - 1);\n\n"
                "        _xCameraUpdate(cam, sdt);\n"
                "    }\n"
                "    /* psp_hoist_icamera_update_pos */\n"
                "    iCameraUpdatePos(cam->lo_cam, &cam->mat);\n"
                "}"
            )
            if txt.count(old_cam) != 1:
                raise ValueError("Expected exact xCameraUpdate iCameraUpdatePos hoist anchor")
            txt = txt.replace(old_cam, new_cam, 1)
    elif rel_posix == "src/SB/Core/x/xParSys.cpp":
        if "has_any_par" not in txt:
            skip_body = (
                "    xParSys* s = (xParSys*)b;\n"
                "    if (!s || !s->group) return;\n"
                "    bool has_any_par = false;\n"
                "    for (xParGroup* cg = s->group; cg != NULL; cg = cg->m_next)\n"
                "    {\n"
                "        if (cg->m_active && cg->m_visible && cg->m_alive && !cg->m_culled &&\n"
                "            cg->draw != NULL && cg->m_root != NULL)\n"
                "        {\n"
                "            has_any_par = true;\n"
                "            break;\n"
                "        }\n"
                "    }\n"
                "    if (!has_any_par) return;\n"
                "    zRenderState(SDRS_Particles);"
            )
            txt = txt.replace(
                "    xParSys* s = (xParSys*)b;\n    zRenderState(SDRS_Particles);",
                skip_body,
                1,
            ).replace(
                "    xParSys* s = (xParSys*)b;\r\n    zRenderState(SDRS_Particles);",
                skip_body.replace("\n", "\r\n"),
                1,
            ).replace(
                "if (g->m_active && g->m_visible && g->m_alive && !g->m_culled && g->draw != NULL)",
                "if (g->m_active && g->m_visible && g->m_alive && !g->m_culled && g->draw != NULL && g->m_root != NULL)",
                1,
            )
        draw = "            g->draw(s, g);"
        begin = "            xRenderStateSetTexture(s->txtr_particle);"
        if txt.count(draw) != 1 or txt.count(begin) != 1:
            raise ValueError("Expected one xParSysRender group submission")
        txt = txt.replace(
            begin,
            "            const int effect = psp_port_particle_kind(s->id);\n"
            "            uint64_t effect_start;\n"
            "            if (!psp_port_particle_begin(effect, g->m_num_of_particles, &effect_start))\n"
            "            {\n"
            "                g = g->m_next;\n"
            "                continue;\n"
            "            }\n" + begin,
        ).replace(draw, draw + "\n            psp_port_particle_end(effect, effect_start);")
        if "psp_gu_sphere_visible" not in txt:
            old_par_cull = (
                "        RwSphere testSphere;\n"
                "        testSphere.center = *(RwV3d*)&p->m_pos;\n"
                "        testSphere.radius = p->m_size;\n"
                "        \n"
                "        if (RwCameraFrustumTestSphere(globals.camera.lo_cam, &testSphere))"
            )
            new_par_cull = (
                "        if (p->m_size <= 0.0f || p->m_c[3] == 0)\n"
                "        {\n"
                "            p = p->m_next;\n"
                "            continue;\n"
                "        }\n"
                "        if (psp_gu_sphere_visible(p->m_pos.x, p->m_pos.y, p->m_pos.z, p->m_size))"
            )
            if txt.count(old_par_cull) != 1:
                raise ValueError("Expected par_sprite_update frustum test anchor in xParSys.cpp")
            txt = txt.replace(old_par_cull, new_par_cull, 1)
            old_piv = (
                "            xVec3& loc = *pool.pos;\n"
                "            loc = p->m_pos;\n"
                "            loc += offset_right * p->m_size;\n"
                "            loc += offset_up * p->m_size;"
            )
            new_piv = (
                "            xVec3& loc = *pool.pos;\n"
                "            loc = p->m_pos;\n"
                "            if (pivot & 0x78u)\n"
                "            {\n"
                "                loc.x += (offset_right.x + offset_up.x) * p->m_size;\n"
                "                loc.y += (offset_right.y + offset_up.y) * p->m_size;\n"
                "                loc.z += (offset_right.z + offset_up.z) * p->m_size;\n"
                "            }"
            )
            if txt.count(old_piv) != 1:
                raise ValueError("Expected par_sprite_update pivot offset anchor in xParSys.cpp")
            txt = txt.replace(old_piv, new_piv, 1)
    elif rel_posix == "src/SB/Core/x/xParCmd.cpp":
        old_get_size = (
            "U32 xParCmdGetSize(U32 parType)\n"
            "{\n"
            "    for (S32 i = 0; i < XPARCMD_TYPE_COUNT; i++)\n"
            "    {\n"
            "        if (sCmdInfo[i].type == parType)\n"
            "        {\n"
            "            return sCmdInfo[i].size;\n"
            "        }\n"
            "    }\n\n"
            "    return 0;\n"
            "}"
        )
        new_get_size = (
            "U32 xParCmdGetSize(U32 parType)\n"
            "{\n"
            "    if (parType < XPARCMD_TYPE_COUNT && sCmdInfo[parType].type == parType)\n"
            "    {\n"
            "        return sCmdInfo[parType].size;\n"
            "    }\n"
            "    return 0;\n"
            "}"
        )
        old_get_fn = (
            "xParCmdUpdateFunc xParCmdGetUpdateFunc(U32 parType)\n"
            "{\n"
            "    for (S32 i = 0; i < XPARCMD_TYPE_COUNT; i++)\n"
            "    {\n"
            "        if (sCmdInfo[i].type == parType)\n"
            "        {\n"
            "            return sCmdInfo[i].func;\n"
            "        }\n"
            "    }\n\n"
            "    return NULL;\n"
            "}"
        )
        new_get_fn = (
            "xParCmdUpdateFunc xParCmdGetUpdateFunc(U32 parType)\n"
            "{\n"
            "    if (parType < XPARCMD_TYPE_COUNT && sCmdInfo[parType].type == parType)\n"
            "    {\n"
            "        return sCmdInfo[parType].func;\n"
            "    }\n"
            "    return NULL;\n"
            "}"
        )
        if txt.count(old_get_size) != 1 or txt.count(old_get_fn) != 1:
            raise ValueError("Expected xParCmdGetSize/xParCmdGetUpdateFunc anchors in xParCmd.cpp")
        txt = txt.replace(old_get_size, new_get_size, 1).replace(old_get_fn, new_get_fn, 1)
    elif rel_posix == "src/SB/Core/x/xParGroup.cpp":
        old_anim = (
            "            i->m_c[0] = i->m_cfl[0] = clamp(i->m_cvel[0] * dt + i->m_cfl[0], 0.0f, 255.0f);\n"
            "            i->m_c[1] = i->m_cfl[1] = clamp(i->m_cvel[1] * dt + i->m_cfl[1], 0.0f, 255.0f);\n"
            "            i->m_c[2] = i->m_cfl[2] = clamp(i->m_cvel[2] * dt + i->m_cfl[2], 0.0f, 255.0f);\n"
            "            i->m_c[3] = i->m_cfl[3] = clamp(i->m_cvel[3] * dt + i->m_cfl[3], 0.0f, 255.0f);"
        )
        new_anim = (
            "            if (i->m_cvel[0] != 0.0f) i->m_c[0] = i->m_cfl[0] = clamp(i->m_cvel[0] * dt + i->m_cfl[0], 0.0f, 255.0f);\n"
            "            if (i->m_cvel[1] != 0.0f) i->m_c[1] = i->m_cfl[1] = clamp(i->m_cvel[1] * dt + i->m_cfl[1], 0.0f, 255.0f);\n"
            "            if (i->m_cvel[2] != 0.0f) i->m_c[2] = i->m_cfl[2] = clamp(i->m_cvel[2] * dt + i->m_cfl[2], 0.0f, 255.0f);\n"
            "            if (i->m_cvel[3] != 0.0f) i->m_c[3] = i->m_cfl[3] = clamp(i->m_cvel[3] * dt + i->m_cfl[3], 0.0f, 255.0f);"
        )
        if txt.count(old_anim) != 1:
            raise ValueError("Expected xParGroupAnimate color velocity anchor in xParGroup.cpp")
        txt = txt.replace(old_anim, new_anim, 1)
    elif rel_posix == "src/SB/Game/zParPTank.cpp":
        txt = txt.replace(
            "if ((!zGameIsPaused() || zp == sMenuBubblePTank) && zp->ptank)",
            "if (zp->num_particles && (!zGameIsPaused() || zp == sMenuBubblePTank) && zp->ptank)",
            1,
        )
        draw = "                zp->ptank->renderCallBack(zp->ptank);"
        if txt.count(draw) != 1:
            raise ValueError("Expected one zParPTankRender submission")
        txt = txt.replace(
            draw,
            "                const int effect = zp == sSparklePTank ? psp_port_shiny_particle_kind() : -1;\n"
            "                uint64_t effect_start;\n"
            "                if (psp_port_particle_begin(effect, zp->num_particles, &effect_start))\n"
            "                {\n"
            "                    zp->ptank->renderCallBack(zp->ptank);\n"
            "                    psp_port_particle_end(effect, effect_start);\n"
            "                }",
        )
    elif rel_posix == "src/SB/Core/x/xTRC.h":
        txt = txt.replace("_tagTRCPadInfo gTrcPad[];", "extern _tagTRCPadInfo gTrcPad[4];")
        txt = txt.replace("_tagTRCState gTrcDisk[];", "extern _tagTRCState gTrcDisk[2];")
    elif rel_posix == "src/SB/Core/x/xstransvc.cpp":
        if '#include "psp_localization.h"' not in txt:
            txt = txt.replace('#include "xstransvc.h"', '#include "xstransvc.h"\n#include "psp_localization.h"', 1)
        old_find_ok = (
            "            else\n"
            "            {\n"
            "                if (size != NULL)\n"
            "                {\n"
            "                    *size = g_pkrf->GetAssetSize(sdata->spkg, aid);\n"
            "                }\n"
            "            }\n"
            "            break;"
        )
        new_find_ok = (
            "            else\n"
            "            {\n"
            "                uint32_t loc_sz = 0;\n"
            "                void* loc_mem = psp_loc_override_text_asset(sdata->scnid, aid, &loc_sz);\n"
            "                if (loc_mem != NULL)\n"
            "                {\n"
            "                    st_PKR_ASSET_TOCINFO loc_ti;\n"
            "                    if (g_pkrf->GetAssetInfo(sdata->spkg, aid, &loc_ti) && loc_ti.typeref &&\n"
            "                        loc_ti.typeref->typetag == 'TEXT')\n"
            "                    {\n"
            "                        memloc = loc_mem;\n"
            "                        if (size != NULL) *size = loc_sz;\n"
            "                        break;\n"
            "                    }\n"
            "                }\n"
            "                if (size != NULL)\n"
            "                {\n"
            "                    *size = g_pkrf->GetAssetSize(sdata->spkg, aid);\n"
            "                }\n"
            "            }\n"
            "            break;"
        )
        txt = txt.replace(old_find_ok, new_find_ok, 1)
        # Stripped audio has no playable payload, but its TOC still supplies the
        # SNDS/SND type required by dialogue parsing and virtual voice timing.
        if "S32 xSTGetAssetInfo(U32 aid," in txt:
            start = txt.index("S32 xSTGetAssetInfo(U32 aid,")
            end = txt.index("S32 xSTGetAssetInfoByType(", start)
            info = txt[start:end].replace(
                "    return rc;\n}",
                "    if (!rc)\n    {\n"
                "        for (S32 i = 0; i < scncnt; ++i)\n        {\n"
                "            st_STRAN_SCENE* sdata = XST_nth_locked(i);\n"
                "            if (sdata->spkg && g_pkrf->GetAssetInfo(sdata->spkg, aid, tocainfo))\n"
                "            {\n                rc = 1;\n                break;\n            }\n"
                "        }\n    }\n    return rc;\n}", 1,
            )
            txt = txt[:start] + info + txt[end:]
        # Avoid infinite GameCube DVD retry loop when a .HIP file is not present on Memory Stick.
        txt = txt.replace("} while (i == 0);", "} while (0);", 1)
    elif rel_posix == "src/SB/Core/x/xSpline.cpp":
        # Do not override newlib libm double sqrt(double) with PowerPC __frsqrte loop.
        txt = txt.replace(
            "#if !defined(PS2)\r\n// We don't have the implementation provided\r\ndouble sqrt(double x)",
            "#if !defined(PS2) && !defined(BFBB_PSP_PORT)\r\n// We don't have the implementation provided\r\ndouble sqrt(double x)",
            1,
        ).replace(
            "#if !defined(PS2)\n// We don't have the implementation provided\ndouble sqrt(double x)",
            "#if !defined(PS2) && !defined(BFBB_PSP_PORT)\n// We don't have the implementation provided\ndouble sqrt(double x)",
            1,
        )
    elif rel_posix == "src/SB/Game/zCutsceneMgr.cpp":
        if "psp_cutscene_update(t->csn, dt)" not in txt:
            txt = txt.replace('#include "zCutsceneMgr.h"',
                              '#include "zCutsceneMgr.h"\nextern S32 psp_cutscene_update(xCutscene*, F32);', 1)
            txt = txt.replace('xCutscene_Update(t->csn, dt)', 'psp_cutscene_update(t->csn, dt)')
        # Until Stage 5 implements iCSFileOpen/iCSLoadStep streaming, xCutscene_LoadStart()
        # returns 0. Leaving globals.cmgr set with csn->Ready==0 traps zCameraUpdate in
        # zcam_flypaused=1 forever (locking camera & controls after skipping JF01 intro fly).
        # Cleanly destroy the unloaded cutscene, restore player control/music, and fire finish events.
        cs_old_crlf = (
            "            if (t->csn != NULL)\r\n"
            "            {\r\n"
            "                xCutscene_LoadStart(t->csn);\r\n"
            "                globals.cmgr = t;\r\n"
            "                t->oldfov = xCameraGetFOV(&globals.camera);\r\n"
            "            }"
        )
        cs_new = (
            "            if (t->csn != NULL && xCutscene_LoadStart(t->csn))\n"
            "            {\n"
            "                globals.cmgr = t;\n"
            "                t->oldfov = xCameraGetFOV(&globals.camera);\n"
            "            }\n"
            "            else\n"
            "            {\n"
            "                if (t->csn != NULL) { xCutscene_Destroy(t->csn); t->csn = NULL; }\n"
            "                zEntPlayerControlOn(CONTROL_OWNER_CUTSCENE);\n"
            "                zMusicUnpause(0);\n"
            "                zEntEvent(to, to, 0x13);\n"
            "                zEntEvent(to, to, 0xbf);\n"
            "            }"
        )
        txt = txt.replace(cs_old_crlf, cs_new, 1).replace(cs_old_crlf.replace("\r\n", "\n"), cs_new, 1)
        # A true asynchronous read can fail after LoadStart. Never consume a
        # partial CSN buffer or leave FinishLoad/player control waiting forever.
        if "psp_cutscene_read_failed" not in txt and "void zCutsceneMgrUpdate(" in txt:
            txt = txt.replace('#include "zCutsceneMgr.h"',
                              '#include "zCutsceneMgr.h"\nextern "C" int psp_cutscene_read_failed(void*);\n'
                              'void zCutsceneMgrFinishExit(xBase*);', 1)
            abort_read = (
                "if (psp_cutscene_read_failed(t->csn))\n"
                "    {\n"
                "        void* psp_failed_csn = t->csn;\n"
                "        zEntEvent(to, to, 0x13);\n"
                "        zEntEvent(to, to, 0xbf);\n"
                "        zCutsceneMgrFinishExit(to);\n"
                "        if (globals.cmgr == t) globals.cmgr = NULL;\n"
                "        if (t->csn == psp_failed_csn) t->csn = NULL;\n"
                "        xCameraSetFOV(&globals.camera, t->oldfov);\n"
                "        zMusicUnpause(0);\n"
                "        return;\n"
                "    }"
            )
            load_step = "iCSLoadStep(t->csn);"
            if txt.count(load_step) != 2:
                raise ValueError("Cutscene asynchronous read failure guards: source drift")
            txt = txt.replace(load_step, load_step + "\n    " + abort_read)
            update_start = ("void zCutsceneMgrUpdate(xBase* to, xScene* sc, F32 dt)\n"
                            "{\n    zCutsceneMgr* t = (zCutsceneMgr*)to;")
            if update_start not in txt:
                raise ValueError("Cutscene update asynchronous read failure guard: source drift")
            txt = txt.replace(update_start, update_start + "\n    " + abort_read, 1)
    elif rel_posix == "src/SB/Core/x/xCutscene.cpp":
        txt = txt.replace(
            "float std::atan(float x)\n{\n    return std::atanf(x);\n}",
            "// std::atan(float) is already provided by newlib <cmath>",
        ).replace(
            "float std::atan(float x)\r\n{\r\n    return std::atanf(x);\r\n}",
            "// std::atan(float) is already provided by newlib <cmath>",
        )
        # Disable GC offscreen shadow-map render pass inside cutscenes (PSP has no shadow-map RT).
        txt = txt.replace(
            "if (shadowBits && xVec3Dist(camVec, (xVec3*)&animMat[0].pos) < 25.0f &&",
            "if (0 && shadowBits && xVec3Dist(camVec, (xVec3*)&animMat[0].pos) < 25.0f &&",
            1,
        )
    elif rel_posix == "src/SB/Core/x/xVec3.cpp":
        txt = txt.replace(
            "asm F32 xVec3Dot(const register xVec3* a, const register xVec3* b)",
            "F32 xVec3Dot(const xVec3* a, const xVec3* b)",
        )
    elif rel_posix == "src/SB/Core/x/xMath3.cpp":
        old_mul = "void xMat4x3Mul(xMat4x3* o, const xMat4x3* a, const xMat4x3* b)\n{"
        old_mul_crlf = "void xMat4x3Mul(xMat4x3* o, const xMat4x3* a, const xMat4x3* b)\r\n{"
        new_mul = (
            "void xMat4x3Mul(xMat4x3* o, const xMat4x3* a, const xMat4x3* b)\n"
            "{\n"
            "    if (g_psp_vfpu_enabled && psp_vfpu_xmat4x3_mul(o, a, b)) return;"
        )
        if old_mul in txt:
            txt = txt.replace(old_mul, new_mul, 1)
        elif old_mul_crlf in txt:
            txt = txt.replace(old_mul_crlf, new_mul.replace("\n", "\r\n"), 1)
    elif rel_posix == "src/SB/Core/x/xEnt.cpp":
        txt = txt.replace("\r\n", "\n")
        if "if (!ent.model || !ent.frame) return;" not in txt:
            txt = txt.replace(
                "    void update_stacked_entity(xScene& sc, xEnt& ent, F32 dt)\n    {",
                "    void update_stacked_entity(xScene& sc, xEnt& ent, F32 dt)\n    {\n        if (!ent.model || !ent.frame) return;",
                1,
            )
        if "if (!ent || !ent->frame || !sc) return;" not in txt:
            txt = txt.replace(
                "void xEntApplyPhysics(xEnt* ent, xScene* sc, F32 dt)\n{",
                "void xEntApplyPhysics(xEnt* ent, xScene* sc, F32 dt)\n{\n    if (!ent || !ent->frame || !sc) return;",
                1,
            )
        if "psp_defer_mode" not in txt:
            if "psp_model_render2d.h" not in txt:
                txt = '#include "psp_model_render2d.h"\n' + txt
            txt = txt.replace(
                "        xModelEval(ent->model);\n",
                "        bool psp_amb_plat = false;\n"
                "        if (ent->baseType == 6 && ent->num_updates > 2 &&\n"
                "            !(ent->moreFlags & 0x20) && !ent->endUpdate &&\n"
                "            ent->model && ent->model->Data && ent->model->Mat &&\n"
                "            ent->model->BoneCount > 1 && ent->model->BoneCount <= 8 &&\n"
                "            !ent->model->Next && !ent->model->Surf &&\n"
                "            !(ent->model->Flags & 0x80) &&\n"
                "            (ent->model->Scale.x == 0.0f || (ent->model->Scale.x > 0.0f && ent->model->Scale.y > 0.0f && ent->model->Scale.z > 0.0f)) &&\n"
                "            ent->model->Alpha == 1.0f && ent->model->RedMultiplier == 1.0f &&\n"
                "            ent->model->GreenMultiplier == 1.0f && ent->model->BlueMultiplier == 1.0f &&\n"
                "            ent->model->Anim && ent->model->Anim->NumSingle == 1 &&\n"
                "            ent->model->Anim->BeforeAnimMatrices == NULL)\n"
                "        {\n"
                "            xAnimSingle* psp_s = ent->model->Anim->Single;\n"
                "            if (psp_s && (!psp_s->Blend || !psp_s->Blend->State) && !psp_s->Tran && !psp_s->Sync &&\n"
                "                psp_s->State && !psp_s->State->BeforeAnimMatrices &&\n"
                "                !psp_s->State->MultiFile && !psp_s->State->BoneBlend &&\n"
                "                psp_s->State->Data && psp_s->State->Data->NumAnims[0] == 1 &&\n"
                "                psp_s->State->Data->NumAnims[1] == 1 &&\n"
                "                psp_s->State->Data->RawData && psp_s->State->Data->RawData[0] &&\n"
                "                psp_s->State->Data->TimeOffset == 0.0f &&\n"
                "                !(psp_s->State->Data->FileFlags & 0xF000u))\n"
                "            {\n"
                "                const bool psp_static_pose = (psp_s->CurrentSpeed == 0.0f && psp_s->State->Speed == 0.0f && psp_s->Time == 0.0f);\n"
                "                const bool psp_idle_loop = ((psp_s->State->Flags & 0x10u) != 0u);\n"
                "                if (psp_static_pose || psp_idle_loop)\n"
                "                {\n"
                "                    const F32 psp_dur = psp_s->State->Data->Duration;\n"
                "                    const F32 psp_t = psp_static_pose ? 0.0f : psp_s->Time;\n"
                "                    if (psp_dur > 0.05f &&\n"
                "                        psp_ambient_pose_prepare_ex(ent->model, ent->model->Data,\n"
                "                                                    psp_s->State->Data->RawData[0],\n"
                "                                                    psp_t >= 0.0f ? psp_t : 0.0f,\n"
                "                                                    psp_dur, psp_static_pose ? 1 : 0, 2))\n"
                "                    {\n"
                "                        psp_amb_plat = true;\n"
                "                    }\n"
                "                }\n"
                "            }\n"
                "        }\n"
                "        int psp_defer_mode = 0;\n"
                "        if (!psp_amb_plat && (ent->baseType == 43 || ent->baseType == 11 || ent->baseType == 12 ||\n"
                "             ent->baseType == 24 || ent->baseType == 27) &&\n"
                "            !(ent->moreFlags & 0x20) && !ent->endUpdate &&\n"
                "            ent->model->Anim && ent->model->BoneCount > 1 &&\n"
                "            !ent->model->Anim->BeforeAnimMatrices &&\n"
                "            !(ent->model->Anim->Single && ent->model->Anim->Single->State &&\n"
                "              ent->model->Anim->Single->State->BeforeAnimMatrices) &&\n"
                "            ent->num_updates > 2)\n"
                "        {\n"
                "            const F32 psp_br = (ent->bound.type == 1) ? ent->bound.sph.r : 0.0f;\n"
                "            const F32 psp_mr = ent->model->Data ? ent->model->Data->boundingSphere.radius : 3.0f;\n"
                "            psp_defer_mode = psp_port_defer_model_eval(ent->model,\n"
                "                                      ent->model->Mat->pos.x, ent->model->Mat->pos.y, ent->model->Mat->pos.z,\n"
                "                                      (psp_br > psp_mr) ? psp_br : psp_mr,\n"
                "                                      ent->id);\n"
                "        }\n"
                "        if (psp_amb_plat)\n"
                "        {\n"
                "        }\n"
                "        else if (psp_defer_mode != 0)\n"
                "        {\n"
                "            extern void xModelEvalSingle(xModelInstance* modelInst);\n"
                "            psp_port_note_anim_skip_hier(ent->model->Mat + 1);\n"
                "            for (xModelInstance* psp_ch = ent->model->Next; psp_ch != NULL; psp_ch = psp_ch->Next)\n"
                "            {\n"
                "                if (psp_defer_mode == 2)\n"
                "                {\n"
                "                    psp_port_mark_deferred_eval(psp_ch);\n"
                "                    if (psp_ch->BoneCount > 1) psp_port_note_anim_skip_hier(psp_ch->Mat + 1);\n"
                "                }\n"
                "                else if (!psp_ch->Anim)\n"
                "                {\n"
                "                    xModelEvalSingle(psp_ch);\n"
                "                }\n"
                "                else if (psp_ch->BoneCount > 1)\n"
                "                {\n"
                "                    psp_port_note_anim_skip_hier(psp_ch->Mat + 1);\n"
                "                }\n"
                "            }\n"
                "        }\n"
                "        else\n"
                "        {\n"
                "            xModelEval(ent->model);\n"
                "            if (ent->model && ent->model->Mat && ent->model->BoneCount > 1)\n"
                "            {\n"
                "                psp_port_note_anim_throttle_hier(ent->model->Mat + 1);\n"
                "                for (xModelInstance* psp_ch = ent->model->Next; psp_ch != NULL; psp_ch = psp_ch->Next)\n"
                "                {\n"
                "                    if (psp_ch->BoneCount > 1 && psp_ch->Mat) psp_port_note_anim_throttle_hier(psp_ch->Mat + 1);\n"
                "                }\n"
                "            }\n"
                "        }\n",
                1,
            )
    elif rel_posix == "src/SB/Core/x/xGrid.h":
        if "const F32 maxx = (grid.nx > 0)" not in txt:
            old_gidx = (
                "    x = (x - grid.minx) * grid.inv_csizex;\n"
                "    z = (z - grid.minz) * grid.inv_csizez;\n"
                "    index.x = range_limit<U16>((U16)x, 0, grid.nx - 1);\n"
                "    index.z = range_limit<U16>((U16)z, 0, grid.nz - 1);"
            )
            old_gidx_crlf = old_gidx.replace("\n", "\r\n")
            new_gidx = (
                "    x = (x - grid.minx) * grid.inv_csizex;\n"
                "    z = (z - grid.minz) * grid.inv_csizez;\n"
                "    const F32 maxx = (grid.nx > 0) ? (F32)(grid.nx - 1) : 0.0f;\n"
                "    const F32 maxz = (grid.nz > 0) ? (F32)(grid.nz - 1) : 0.0f;\n"
                "    if (!(x >= 0.0f)) x = 0.0f; else if (x > maxx) x = maxx;\n"
                "    if (!(z >= 0.0f)) z = 0.0f; else if (z > maxz) z = maxz;\n"
                "    index.x = (U16)x;\n"
                "    index.z = (U16)z;"
            )
            if old_gidx in txt:
                txt = txt.replace(old_gidx, new_gidx, 1)
            elif old_gidx_crlf in txt:
                txt = txt.replace(old_gidx_crlf, new_gidx.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected get_grid_index anchor in xGrid.h")
        txt = txt.replace(
            "    xGridIterator it;",
            "    xGridIterator it = { 0, 0, 0 };",
            1,
        )
    elif rel_posix == "src/SB/Core/x/xGrid.cpp":
        # IEEE NaN fails MAX(0.0f, x) / MIN(nx-1, x) comparisons and casts via
        # MIPS trunc.w.s to 0x7FFFFFFF (INT_MAX), hanging grid loops forever.
        if "if (!(cgridx >= 0.0f))" not in txt:
            old_add = (
                "    S32 x = (S32)MIN(grid->nx - 1, MAX(0.0f, cgridx));\n"
                "    S32 z = (S32)MIN(grid->nz - 1, MAX(0.0f, cgridz));"
            )
            old_add_crlf = old_add.replace("\n", "\r\n")
            new_add = (
                "    const F32 maxx = (grid->nx > 0) ? (F32)(grid->nx - 1) : 0.0f;\n"
                "    const F32 maxz = (grid->nz > 0) ? (F32)(grid->nz - 1) : 0.0f;\n"
                "    if (!(cgridx >= 0.0f)) cgridx = 0.0f; else if (cgridx > maxx) cgridx = maxx;\n"
                "    if (!(cgridz >= 0.0f)) cgridz = 0.0f; else if (cgridz > maxz) cgridz = maxz;\n"
                "    S32 x = (S32)cgridx;\n"
                "    S32 z = (S32)cgridz;"
            )
            if old_add in txt:
                txt = txt.replace(old_add, new_add, 1)
            elif old_add_crlf in txt:
                txt = txt.replace(old_add_crlf, new_add.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected xGridAdd clamp anchor in xGrid.cpp")
        if "if (!(pgridx >= 0.0f))" not in txt:
            old_get = (
                "    grx = (S32)MIN(grid->nx - 1, MAX(0.0f, pgridx));\n"
                "    grz = (S32)MIN(grid->nz - 1, MAX(0.0f, pgridz));"
            )
            old_get_crlf = old_get.replace("\n", "\r\n")
            new_get = (
                "    const F32 maxx = (grid->nx > 0) ? (F32)(grid->nx - 1) : 0.0f;\n"
                "    const F32 maxz = (grid->nz > 0) ? (F32)(grid->nz - 1) : 0.0f;\n"
                "    if (!(pgridx >= 0.0f)) pgridx = 0.0f; else if (pgridx > maxx) pgridx = maxx;\n"
                "    if (!(pgridz >= 0.0f)) pgridz = 0.0f; else if (pgridz > maxz) pgridz = maxz;\n"
                "    grx = (S32)pgridx;\n"
                "    grz = (S32)pgridz;"
            )
            if old_get in txt:
                txt = txt.replace(old_get, new_get, 1)
            elif old_get_crlf in txt:
                txt = txt.replace(old_get_crlf, new_get.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected xGridGetCell clamp anchor in xGrid.cpp")
    elif rel_posix == "src/SB/Core/x/xScene.cpp":
        # Remove unconditional r->flags |= (XRAY3_USE_MIN | XRAY3_USE_MAX) in xRayHitsGrid
        # so callers that pass only XRAY3_USE_MAX (like SpatulaGrabCB) do not dereference
        # uninitialized r->min_t, and bail out early on empty grids or non-finite endpoints.
        if "if (!grid || !grid->cells || grid->nx <= 0 || grid->nz <= 0)" not in txt:
            old_head = (
                "    xLine3 ln;\n"
                "    xGridIterator it;\n"
                "\n"
                "    r->flags |= (XRAY3_USE_MIN | XRAY3_USE_MAX);"
            )
            old_head_crlf = old_head.replace("\n", "\r\n")
            new_head = (
                "    if (!grid || !grid->cells || grid->nx <= 0 || grid->nz <= 0)\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    xLine3 ln;\n"
                "    xGridIterator it = { 0, 0, 0 };"
            )
            if old_head in txt:
                txt = txt.replace(old_head, new_head, 1)
            elif old_head_crlf in txt:
                txt = txt.replace(old_head_crlf, new_head.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected xRayHitsGrid header anchor in xScene.cpp")
        if "!(ln.p1.x > -1e18f && ln.p1.x < 1e18f" not in txt:
            old_end = (
                "    ln.p2.x = ln.p1.x + ln.p2.x;\n"
                "    ln.p2.y = ln.p1.y + ln.p2.y;\n"
                "    ln.p2.z = ln.p1.z + ln.p2.z;"
            )
            old_end_crlf = old_end.replace("\n", "\r\n")
            new_end = (
                "    ln.p2.x = ln.p1.x + ln.p2.x;\n"
                "    ln.p2.y = ln.p1.y + ln.p2.y;\n"
                "    ln.p2.z = ln.p1.z + ln.p2.z;\n"
                "    if (!(ln.p1.x > -1e18f && ln.p1.x < 1e18f &&\n"
                "          ln.p1.y > -1e18f && ln.p1.y < 1e18f &&\n"
                "          ln.p1.z > -1e18f && ln.p1.z < 1e18f &&\n"
                "          ln.p2.x > -1e18f && ln.p2.x < 1e18f &&\n"
                "          ln.p2.y > -1e18f && ln.p2.y < 1e18f &&\n"
                "          ln.p2.z > -1e18f && ln.p2.z < 1e18f &&\n"
                "          r->dir.x == r->dir.x && r->dir.z == r->dir.z))\n"
                "    {\n"
                "        return;\n"
                "    }"
            )
            if old_end in txt:
                txt = txt.replace(old_end, new_end, 1)
            elif old_end_crlf in txt:
                txt = txt.replace(old_end_crlf, new_end.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected xRayHitsGrid endpoint anchor in xScene.cpp")
    elif rel_posix == "src/SB/Core/x/xBound.cpp":
        txt = txt.replace(
            "    xIsect isect;",
            "    xIsect isect = {};\n    isect.penned = 1.0f;",
            1,
        ).replace(
            "static void xBoundOBBIsectRay(const xBox* b, const xMat4x3* m, const xRay3* r, xIsect* isect)\n{",
            "static void xBoundOBBIsectRay(const xBox* b, const xMat4x3* m, const xRay3* r, xIsect* isect)\n{\n    if (!m) { iBoxIsectRay(b, r, isect); return; }",
            1,
        ).replace(
            "static void xBoundOBBIsectRay(const xBox* b, const xMat4x3* m, const xRay3* r, xIsect* isect)\r\n{",
            "static void xBoundOBBIsectRay(const xBox* b, const xMat4x3* m, const xRay3* r, xIsect* isect)\r\n{\r\n    if (!m) { iBoxIsectRay(b, r, isect); return; }",
            1,
        )
    elif rel_posix == "src/SB/Core/x/xEntBoulder.cpp":
        txt_lf = txt.replace("\r\n", "\n")
        # 1) Route BUBBLEBOWL through one-pass pspFXBubbleBounceRender (no FBMSK/alpha=0 Z-prepass,
        #    no s_mat_alpha churn, enables VERTEXALPHAENABLE for translucent bubble).
        old_bb_cb = "        ent->model->Data->renderCallBack = xFXBubbleRender;"
        new_bb_cb = (
            "        extern RpAtomic* pspFXBubbleBounceRender(RpAtomic* atomic);\n"
            "        ent->model->Data->renderCallBack = pspFXBubbleBounceRender;"
        )
        if "pspFXBubbleBounceRender" not in txt_lf:
            if old_bb_cb not in txt_lf:
                raise ValueError("Expected BUBBLEBOWL renderCallBack anchor in xEntBoulder.cpp")
            txt_lf = txt_lf.replace(old_bb_cb, new_bb_cb, 1)
        # 2) Adaptive substepping for BUBBLEBOWL capped to retail 60-Hz step (<=0.32m;
        #    18.5 m/s / 60 Hz = 0.308m) so thin paddlewheel blades (0.15m) are never
        #    overshot at PSP 20-34 FPS, while staying large enough to reach recessed
        #    button_housing buttons in BC02/BC03 (whose 0.76-0.80m lip is lower than
        #    the 0.976m ball diameter and blocks smaller steps like 0.12m).
        old_upd_hdr = "void xEntBoulder_Update(xEntBoulder* ent, xScene* sc, F32 dt)\n{"
        new_upd_hdr = "static void xEntBoulder_Update_SingleStep(xEntBoulder* ent, xScene* sc, F32 dt, S32 psp_emit_fx)\n{"
        old_streak = "    if ((sBubbleStreakID != 0xDEAD) && (globals.player.bubblebowl == ent))"
        new_streak = "    if (psp_emit_fx && (sBubbleStreakID != 0xDEAD) && (globals.player.bubblebowl == ent))"
        old_trail = "    if (numBubbles != 0)\n    {\n        zFX_SpawnBubbleTrail(&ent->bound.sph.center, numBubbles, NULL, &bubVelRnd);\n    }"
        new_trail = "    if (psp_emit_fx && numBubbles != 0)\n    {\n        zFX_SpawnBubbleTrail(&ent->bound.sph.center, numBubbles, NULL, &bubVelRnd);\n    }"
        old_upd_end = (
            "    if (ent->collis == &sBoulderCollis)\n"
            "    {\n"
            "        ent->collis = NULL;\n"
            "    }\n"
            "}\n"
            "\n"
            "S32 xEntBoulder_KilledBySurface("
        )
        new_upd_end = (
            "    if (ent->collis == &sBoulderCollis)\n"
            "    {\n"
            "        ent->collis = NULL;\n"
            "    }\n"
            "}\n"
            "\n"
            "void xEntBoulder_Update(xEntBoulder* ent, xScene* sc, F32 dt)\n"
            "{\n"
            "    S32 n_steps = 1;\n"
            "    if (ent == globals.player.bubblebowl && dt > 0.0f)\n"
            "    {\n"
            "        const F32 step_dist = xVec3Length(&ent->vel) * dt;\n"
            "        if (step_dist > 0.32f)\n"
            "        {\n"
            "            n_steps = (S32)(step_dist / 0.32f) + 1;\n"
            "            if (n_steps > 6) n_steps = 6;\n"
            "        }\n"
            "    }\n"
            "    const F32 sub_dt = dt / (F32)n_steps;\n"
            "    for (S32 step = 0; step < n_steps; ++step)\n"
            "    {\n"
            "        xEntBoulder_Update_SingleStep(ent, sc, sub_dt, (step == 0) ? 1 : 0);\n"
            "        if (ent->update == NULL) break;\n"
            "    }\n"
            "}\n"
            "\n"
            "S32 xEntBoulder_KilledBySurface("
        )
        if "xEntBoulder_Update_SingleStep" not in txt_lf:
            for anchor, label in (
                (old_upd_hdr, "xEntBoulder_Update header"),
                (old_streak, "xFXStreakUpdate"),
                (old_trail, "zFX_SpawnBubbleTrail"),
                (old_upd_end, "xEntBoulder_Update tail"),
            ):
                if anchor not in txt_lf:
                    raise ValueError(f"Expected {label} anchor in xEntBoulder.cpp")
            txt_lf = txt_lf.replace(old_upd_hdr, new_upd_hdr, 1)
            txt_lf = txt_lf.replace(old_streak, new_streak, 1)
            txt_lf = txt_lf.replace(old_trail, new_trail, 1)
            txt_lf = txt_lf.replace(old_upd_end, new_upd_end, 1)
        txt = txt_lf
    elif rel_posix == "src/SB/Game/zNPCTypeBossPatrick.cpp":
        # Fix stage-3 Boss Robo-Patrick Bubble Bowl hit registration on his back:
        # 1) boundList[0..3] (STAT spheres on torso/upper-back bones 39/40/45/46) had an
        #    empty BoundEventCB that killed BUBBLEBOWL (timeToLive=0.05f) and bounced it
        #    before reaching the main NPC bound. Forward eEventHit from BUBBLEBOWL to
        #    boundEnt->driver (zNPCBPatrick), which still enforces bossFlags&4 and back-hit.
        # 2) For DMGTYP_BUBBOWL (vec_hit==NULL), zNPCBPatrick::Damage only checked
        #    player position at impact time; on stage 3 the moving conveyor can carry
        #    SpongeBob past Patrick's back plane while the ball is in flight. Also accept
        #    horizontal ball velocity into Patrick's back (dot(bowl_vel_xz, boss_at) > 0),
        #    while keeping front hits strictly rejected.
        txt_lf = txt.replace("\r\n", "\n")
        old_inc = '#include "zNPCTypeBossPatrick.h"'
        new_inc = '#include "zNPCTypeBossPatrick.h"\n#include "xEntBoulder.h"'
        if '#include "xEntBoulder.h"' not in txt_lf:
            if old_inc not in txt_lf:
                raise ValueError("Expected zNPCTypeBossPatrick.h include anchor")
            txt_lf = txt_lf.replace(old_inc, new_inc, 1)

        old_cb = (
            "S32 BoundEventCB(xBase*, xBase*, U32, const F32*, xBase*)\n"
            "{\n"
            "    return 1;\n"
            "}"
        )
        new_cb = (
            "S32 BoundEventCB(xBase* from, xBase* to, U32 toEvent, const F32* toParam, xBase*)\n"
            "{\n"
            "    if (toEvent == eEventHit && from && from == globals.player.bubblebowl && to)\n"
            "    {\n"
            "        xEnt* boundEnt = (xEnt*)to;\n"
            "        if (boundEnt->driver)\n"
            "        {\n"
            "            zEntEvent(from, boundEnt->driver, eEventHit, toParam);\n"
            "        }\n"
            "    }\n"
            "    return 1;\n"
            "}"
        )
        if "boundEnt->driver" not in txt_lf:
            if txt_lf.count(old_cb) != 1:
                raise ValueError("Expected unique BoundEventCB anchor in zNPCTypeBossPatrick.cpp")
            txt_lf = txt_lf.replace(old_cb, new_cb, 1)

        old_dmg = (
            "            if (xVec3Dot(&toHit, (xVec3*)&this->model->Mat->at) > 0.0f)\n"
            "            {\n"
            "                this->bossFlags |= 8;\n"
            "                this->badHitTimer = 6.0f;\n"
            "            }"
        )
        new_dmg = (
            "            S32 pspBackHit = (xVec3Dot(&toHit, (xVec3*)&this->model->Mat->at) > 0.0f);\n"
            "            if (!pspBackHit && dmg_type == DMGTYP_BUBBOWL && !vec_hit && who)\n"
            "            {\n"
            "                xVec3 bowlDir = ((xEntBoulder*)who)->vel;\n"
            "                bowlDir.y = 0.0f;\n"
            "                if (xVec3Length2(&bowlDir) > 1e-4f)\n"
            "                {\n"
            "                    xVec3Normalize(&bowlDir, &bowlDir);\n"
            "                    if (xVec3Dot(&bowlDir, (xVec3*)&this->model->Mat->at) > 0.0f)\n"
            "                    {\n"
            "                        pspBackHit = 1;\n"
            "                    }\n"
            "                }\n"
            "            }\n"
            "\n"
            "            if (pspBackHit)\n"
            "            {\n"
            "                this->bossFlags |= 8;\n"
            "                this->badHitTimer = 6.0f;\n"
            "            }"
        )
        if "pspBackHit" not in txt_lf:
            if txt_lf.count(old_dmg) != 1:
                raise ValueError("Expected unique back-hit Damage anchor in zNPCTypeBossPatrick.cpp")
            txt_lf = txt_lf.replace(old_dmg, new_dmg, 1)
        txt = txt_lf
    elif rel_posix == "src/SB/Core/x/xShadowSimple.cpp":
        # Platforms use root-space collision geometry even when their visible
        # model is animated, except when the collision proxy has inside-out
        # winding (e.g. KF01-KF05 kelp_leaf_bouncer_coll), where
        # psp_shadow_receiver_model falls back to ent->model.
        original = "    m = ent->model;\n\n    if (iModelNumBones(m->Data) > 1)"
        receiver = (
            "    m = ent->model;\n"
            "    const bool platform = ent->baseType == eBaseTypePlatform;\n"
            "    if (platform)\n"
            "    {\n"
            "        xModelInstance* rm = psp_shadow_receiver_model(ent, NULL);\n"
            "        if (rm) m = rm;\n"
            "    }\n\n"
            "    if (!platform && iModelNumBones(m->Data) > 1)"
        )
        if receiver not in txt:
            if txt.count(original) != 1:
                raise ValueError("Expected one simple-shadow model receiver")
            txt = txt.replace(original, receiver, 1)
    elif rel_posix == "src/SB/Core/x/xJSP.cpp":
        # Clear cached iEnv render plans if JSP_Unload destroys a JSP before BSP_Unload/iEnvFree.
        if "psp_env_on_jsp_destroy(" not in txt:
            old_jsp_destroy = "void xJSP_Destroy(xJSPHeader* jsp)\n{"
            old_jsp_destroy_crlf = old_jsp_destroy.replace("\n", "\r\n")
            new_jsp_destroy = "void xJSP_Destroy(xJSPHeader* jsp)\n{\n    psp_env_on_jsp_destroy(jsp);"
            if old_jsp_destroy in txt:
                txt = txt.replace(old_jsp_destroy, new_jsp_destroy, 1)
            elif old_jsp_destroy_crlf in txt:
                txt = txt.replace(old_jsp_destroy_crlf, new_jsp_destroy.replace("\n", "\r\n"), 1)
            else:
                raise ValueError("Expected xJSP_Destroy anchor in xJSP.cpp")
    elif rel_posix == "src/SB/Core/x/xShadow.cpp":
        # Shadow manager and receiver rewrites live in tools/port_shadow_patches.py.
        pass
    elif rel_posix == "src/SB/Game/zLOD.cpp":
        # Switch authored skinned robot LODs (e.g. robot_chuck_bind LOD1/LOD2 in DB04+)
        # at 0.55x distance (0.3025x squared: 20m->11m, 32m->17.6m) while leaving
        # noRenderDist and rigid prop LOD distances untouched.
        if "psp_gu_atomic_is_skinned" not in txt and "void zLOD_Setup(void)" in txt:
            txt_lf = txt.replace("\r\n", "\n")
            old_lod = (
                "            sTableList[i].lodDist[j] *= sTableList[i].lodDist[j];\n"
                "        }\n"
                "    }\n\n"
                "    sManagerCount = 0;"
            )
            if old_lod not in txt_lf:
                raise ValueError("Expected zLOD_Setup loop anchor in zLOD.cpp")
            txt = txt_lf.replace(
                old_lod,
                "            sTableList[i].lodDist[j] *= sTableList[i].lodDist[j];\n"
                "        }\n"
                "        if (sTableList[i].baseBucket && sTableList[i].lodBucket[0] &&\n"
                "            psp_gu_atomic_is_skinned((*sTableList[i].baseBucket)->OriginalData))\n"
                "        {\n"
                "            for (j = 0; j < 3; j++)\n"
                "            {\n"
                "                sTableList[i].lodDist[j] *= 0.3025f;\n"
                "            }\n"
                "        }\n"
                "    }\n\n"
                "    sManagerCount = 0;",
                1,
            )
    elif rel_posix == "src/SB/Game/zNPCTypeRobot.cpp":
        # Tag ground-moving robots (flg_move & 2, not flying flg_move & 4) on their
        # simple shadow cache so xShadowManager_Render skips ground robot shadows while
        # preserving shadows for airborne/falling/flying robots, bosses, villagers, Tikis, and player.
        if "0x8000u" not in txt and "void zNPCRobot::Reset()" in txt:
            txt_lf = txt.replace("\r\n", "\n")
            old_rst = "    zNPCCommon::Reset();\n\n    hitpoints = cfg_npc->pts_damage;"
            if old_rst not in txt_lf:
                raise ValueError("Expected zNPCRobot::Reset anchor in zNPCTypeRobot.cpp")
            txt = txt_lf.replace(
                old_rst,
                "    zNPCCommon::Reset();\n"
                "    if ((flg_move & 2) && !(flg_move & 4))\n"
                "    {\n"
                "        simpShadow_embedded.flags |= 0x8000u;\n"
                "    }\n\n"
                "    hitpoints = cfg_npc->pts_damage;",
                1,
            )
    elif rel_posix == "src/SB/Game/zFX.cpp":
        # On GameCube (!PS2), zFXGooUpdateInstance loops over every vertex of every water/goo
        # mesh calling xfmod() + isin() twice per vertex into geom->morphTarget->verts.
        # On PSP, static meshes render from pre-baked PSP1 GU vertex arrays (ignoring
        # morphTarget->verts), so this GC loop wasted ~5 ms in PPSSPP (~10 ms on PSP-3000)
        # every single frame in JF01 for zero visible effect.
        txt_lf = txt.replace("\r\n", "\n")
        txt_lf = txt_lf.replace(
            "    if (goo->alpha < 1.0f && goo->atomic != NULL)",
            "    if (0 && goo->alpha < 1.0f && goo->atomic != NULL)",
            1,
        )
        # C2: zFXGooEnable (!PS2) calls RpGeometryCreate() when preLitLum == NULL, which
        # fails/NULL-derefs on this PSP backend and would discard the pre-baked PSP1 buffer.
        # Keep the original geometry intact and guard optional preLitLum / texCoords arrays.
        old_goo_create = "    if (geom->preLitLum == NULL)\n    {"
        new_goo_create = "    if (0 && geom->preLitLum == NULL)\n    {"
        if new_goo_create not in txt_lf:
            if old_goo_create not in txt_lf:
                raise ValueError("Expected zFXGooEnable preLitLum anchor in zFX.cpp")
            txt_lf = txt_lf.replace(old_goo_create, new_goo_create, 1)
        old_goo_copy = (
            "    xVec3* orig_verts = (xVec3*)xMemAllocSize(sizeof(xVec3) * numVertices);\n"
            "    RwRGBA* orig_colors = (RwRGBA*)xMemAllocSize(sizeof(RwRGBA) * numVertices);\n"
            "#if !defined(PS2)\n"
            "    RwTexCoords* orig_uvs = (RwTexCoords*)xMemAllocSize(sizeof(RwTexCoords) * numVertices);\n"
            "    memcpy(orig_verts, geom->morphTarget->verts, (S32)sizeof(xVec3) * numVertices);\n"
            "    memcpy(orig_colors, geom->preLitLum, (S32)sizeof(RwRGBA) * numVertices);\n"
            "    memcpy(orig_uvs, geom->texCoords[0], (S32)sizeof(RwTexCoords) * numVertices);\n"
            "#endif"
        )
        new_goo_copy = (
            "    if (!geom->morphTarget || !geom->morphTarget->verts) return;\n"
            "    xVec3* orig_verts = (xVec3*)xMemAllocSize(sizeof(xVec3) * numVertices);\n"
            "    RwRGBA* orig_colors = (RwRGBA*)xMemAllocSize(sizeof(RwRGBA) * numVertices);\n"
            "#if !defined(PS2)\n"
            "    RwTexCoords* orig_uvs = (RwTexCoords*)xMemAllocSize(sizeof(RwTexCoords) * numVertices);\n"
            "    memcpy(orig_verts, geom->morphTarget->verts, (S32)sizeof(xVec3) * numVertices);\n"
            "    if (geom->preLitLum) memcpy(orig_colors, geom->preLitLum, (S32)sizeof(RwRGBA) * numVertices);\n"
            "    else memset(orig_colors, 0xFF, (S32)sizeof(RwRGBA) * numVertices);\n"
            "    if (geom->texCoords[0]) memcpy(orig_uvs, geom->texCoords[0], (S32)sizeof(RwTexCoords) * numVertices);\n"
            "    else memset(orig_uvs, 0, (S32)sizeof(RwTexCoords) * numVertices);\n"
            "#endif"
        )
        if "if (!geom->morphTarget || !geom->morphTarget->verts) return;" not in txt_lf:
            if old_goo_copy not in txt_lf:
                raise ValueError("Expected zFXGooEnable memcpy anchor in zFX.cpp")
            txt_lf = txt_lf.replace(old_goo_copy, new_goo_copy, 1)
        old_goo_rnd_decl = "#else\nRpAtomic* zFXGooRenderAtomic(class RpAtomic* atomic)"
        new_goo_rnd_decl = (
            "#else\n"
            "extern \"C\" void psp_gu_render_goo_ice_overlay(RpAtomic* atomic, RwTexture* ice_tex,\n"
            "                                              const RwRGBA* prelit, const RwTexCoords* orig_uvs,\n"
            "                                              const U8* alpha_bytes, const RwV3d* ref_pos);\n"
            "RpAtomic* zFXGooRenderAtomic(class RpAtomic* atomic)"
        )
        if "extern \"C\" void psp_gu_render_goo_ice_overlay(" not in txt_lf:
            if old_goo_rnd_decl not in txt_lf:
                raise ValueError("Expected zFXGooRenderAtomic decl anchor in zFX.cpp")
            txt_lf = txt_lf.replace(old_goo_rnd_decl, new_goo_rnd_decl, 1)
        old_goo_rnd_block = (
            "    if (i != 24 && goo->state != zFXGooStateInactive && goo->state != zFXGooStateNormal)\n"
            "    {\n"
            "        RwIm3DVertex* vertexBuffer = gRenderBuffer.m_vertex;\n"
            "        U32 numVerts = 0;\n"
            "        RwIm3DVertex* currentVertBuf;\n"
            "        if (g_txtr_gooFrozen != NULL)\n"
            "        {\n"
            "            RwRenderStateSet(rwRENDERSTATETEXTURERASTER, RwTextureGetRaster(g_txtr_gooFrozen));\n"
            "        }\n"
            "        else\n"
            "        {\n"
            "            RwRenderStateSet(rwRENDERSTATETEXTURERASTER, NULL);\n"
            "        }\n"
            "        RwRenderStateSet(rwRENDERSTATEVERTEXALPHAENABLE, (void*)TRUE);\n"
            "\n"
            "        RpGeometry* geom = RpAtomicGetGeometry(atomic);\n"
            "        RwV3d* verts = geom->morphTarget->verts;\n"
            "        RwRGBA* preLitLum = geom->preLitLum;\n"
            "        if (xabs(goo->max - goo->min) < 1e-5f)\n"
            "        {\n"
            "            goo->max += 1e-5f;\n"
            "        }\n"
            "\n"
            "        F32 a = (-255.0f * goo->alpha) / (goo->max - goo->min);\n"
            "        F32 b = (255.0f * goo->alpha * goo->min) / (goo->max - goo->min);\n"
            "\n"
            "        U8* bytes = (U8*)xMemPushTemp(geom->numVertices);\n"
            "\n"
            "        for (i = 0; i < geom->numVertices; i++)\n"
            "        {\n"
            "            xVec3 tmp;\n"
            "            xVec3Sub(&tmp, (xVec3*)&verts[i], &goo->center);\n"
            "            F32 c = xVec3Length2(&tmp);\n"
            "            c = a * c + b;\n"
            "            c = CLAMP(c, 0.0f, 255.0f);\n"
            "            bytes[i] = (U8)c;\n"
            "        }\n"
            "\n"
            "        RpTriangle* tri = geom->triangles;\n"
            "        for (i = 0; i < geom->numTriangles; numVerts += 3, i++, tri++)\n"
            "        {\n"
            "            if (numVerts > 0x1dd)\n"
            "            {\n"
            "                if (RwIm3DTransform(vertexBuffer, numVerts, NULL, 0x19) != NULL)\n"
            "                {\n"
            "                    RwIm3DRenderPrimitive(rwPRIMTYPETRILIST);\n"
            "                    RwIm3DEnd();\n"
            "                }\n"
            "                numVerts = 0;\n"
            "            }\n"
            "\n"
            "            currentVertBuf = &vertexBuffer[numVerts];\n"
            "            xVec3 a = *(xVec3*)&verts[tri->vertIndex[0]];\n"
            "            xVec3 b = *(xVec3*)&verts[tri->vertIndex[1]];\n"
            "            xVec3 c = *(xVec3*)&verts[tri->vertIndex[2]];\n"
            "\n"
            "            a += refPos;\n"
            "            b += refPos;\n"
            "            c += refPos;\n"
            "\n"
            "            RwIm3DVertexSetPos(&currentVertBuf[0], a.x, 0.02f + a.y, a.z);\n"
            "            RwIm3DVertexSetPos(&currentVertBuf[1], b.x, 0.02f + b.y, b.z);\n"
            "            RwIm3DVertexSetPos(&currentVertBuf[2], c.x, 0.02f + c.y, c.z);\n"
            "\n"
            "            RwUInt16 ai = tri->vertIndex[0];\n"
            "            RwIm3DVertexSetRGBA(&currentVertBuf[0], preLitLum[ai].red, preLitLum[ai].green, preLitLum[ai].blue, bytes[ai]);\n"
            "\n"
            "            RwUInt16 bi = tri->vertIndex[1];\n"
            "            RwIm3DVertexSetRGBA(&currentVertBuf[1], preLitLum[bi].red, preLitLum[bi].green, preLitLum[bi].blue, bytes[bi]);\n"
            "\n"
            "            RwUInt16 ci = tri->vertIndex[2];\n"
            "            RwIm3DVertexSetRGBA(&currentVertBuf[2], preLitLum[ci].red, preLitLum[ci].green, preLitLum[ci].blue, bytes[ci]);\n"
            "\n"
            "            currentVertBuf[0].u = goo->orig_uvs[tri->vertIndex[0]].u;\n"
            "            currentVertBuf[1].u = goo->orig_uvs[tri->vertIndex[1]].u;\n"
            "            currentVertBuf[2].u = goo->orig_uvs[tri->vertIndex[2]].u;\n"
            "            currentVertBuf[0].v = goo->orig_uvs[tri->vertIndex[0]].v;\n"
            "            currentVertBuf[1].v = goo->orig_uvs[tri->vertIndex[1]].v;\n"
            "            currentVertBuf[2].v = goo->orig_uvs[tri->vertIndex[2]].v;\n"
            "        }\n"
            "\n"
            "        if (RwIm3DTransform(vertexBuffer, numVerts, NULL, 0x19) != NULL)\n"
            "        {\n"
            "            RwIm3DRenderPrimitive(rwPRIMTYPETRILIST);\n"
            "            RwIm3DEnd();\n"
            "        }\n"
            "        xMemPopTemp(bytes);\n"
            "    }"
        )
        new_goo_rnd_block = (
            "    if (i != 24 && goo->state != zFXGooStateInactive && goo->state != zFXGooStateNormal)\n"
            "    {\n"
            "        RpGeometry* geom = RpAtomicGetGeometry(atomic);\n"
            "        if (!geom || !geom->morphTarget || !geom->morphTarget->verts || !geom->triangles || !goo->orig_uvs) return atomic;\n"
            "        RwV3d* verts = geom->morphTarget->verts;\n"
            "        RwRGBA* preLitLum = geom->preLitLum;\n"
            "        if (xabs(goo->max - goo->min) < 1e-5f)\n"
            "        {\n"
            "            goo->max += 1e-5f;\n"
            "        }\n"
            "\n"
            "        F32 a = (-255.0f * goo->alpha) / (goo->max - goo->min);\n"
            "        F32 b = (255.0f * goo->alpha * goo->min) / (goo->max - goo->min);\n"
            "\n"
            "        U8* bytes = (U8*)xMemPushTemp(geom->numVertices);\n"
            "\n"
            "        for (i = 0; i < geom->numVertices; i++)\n"
            "        {\n"
            "            xVec3 tmp;\n"
            "            xVec3Sub(&tmp, (xVec3*)&verts[i], &goo->center);\n"
            "            F32 c = xVec3Length2(&tmp);\n"
            "            c = a * c + b;\n"
            "            c = CLAMP(c, 0.0f, 255.0f);\n"
            "            bytes[i] = (U8)c;\n"
            "        }\n"
            "\n"
            "        psp_gu_render_goo_ice_overlay(atomic, g_txtr_gooFrozen, preLitLum, goo->orig_uvs, bytes, (const RwV3d*)&refPos);\n"
            "        xMemPopTemp(bytes);\n"
            "    }"
        )
        if "psp_gu_render_goo_ice_overlay(atomic," not in txt_lf:
            if old_goo_rnd_block not in txt_lf:
                raise ValueError("Expected zFXGooRenderAtomic overlay anchor in zFX.cpp")
            txt_lf = txt_lf.replace(old_goo_rnd_block, new_goo_rnd_block, 1)
        txt = txt_lf
    elif rel_posix == "src/SB/Game/zNPCTypeTiki.cpp":
        # CodeWarrior allowed redeclaring loop variable `i` inside `for (S32 i = 0; ...)` body;
        # GCC C++98 treats the `for` init-statement and body as the same scope.
        old = (
            "        U8 couldBe = TRUE;\r\n"
            "        U8 i;\r\n"
            "\r\n"
            "        for (i = 0; i < 4; ++i)\r\n"
            "        {\r\n"
            "            if (tiki == this->parents[i])\r\n"
            "            {\r\n"
            "                couldBe = FALSE;\r\n"
            "                break;\r\n"
            "            }\r\n"
            "            if (this->parents[i] != NULL)\r\n"
            "            {\r\n"
            "                if (!(this->parents[i]->bound.box.box.upper.x > tiki->bound.box.box.lower.x + 0.1f))\r\n"
            "                    continue;\r\n"
            "                if (!(tiki->bound.box.box.upper.x > this->parents[i]->bound.box.box.lower.x + 0.1f))\r\n"
            "                    continue;\r\n"
            "                if (!(this->parents[i]->bound.box.box.upper.z > tiki->bound.box.box.lower.z + 0.1f))\r\n"
            "                    continue;\r\n"
            "                if (!(tiki->bound.box.box.upper.z > this->parents[i]->bound.box.box.lower.z + 0.1f))\r\n"
        )
        old_lf = old.replace("\r\n", "\n")
        if old in txt or old_lf in txt:
            target = old if old in txt else old_lf
            eol = "\r\n" if "\r\n" in target else "\n"
            idx = txt.index(target)
            end_for = txt.index("    if ((this->tikiFlag & 0x20) != 0)", idx)
            block = txt[idx:end_for]
            block = block.replace(f"U8 i;{eol}", f"U8 parentIdx;{eol}", 1)
            block = block.replace("for (i = 0; i < 4; ++i)", "for (parentIdx = 0; parentIdx < 4; ++parentIdx)", 1)
            block = block.replace("this->parents[i]", "this->parents[parentIdx]")
            block = block.replace("if (i == this->contactParent)", "if (parentIdx == this->contactParent)")
            block = block.replace(f"i = 0;{eol}", f"parentIdx = 0;{eol}", 1)
            block = block.replace("while (this->parents[parentIdx] != NULL)", "while (this->parents[parentIdx] != NULL)", 1)
            block = block.replace(f"                i++;{eol}", f"                parentIdx++;{eol}", 1)
            txt = txt[:idx] + block + txt[end_for:]
        if "psp_tiki_far_alpha" not in txt:
            txt = '#include "psp_prop_lod.h"\n#include "psp_model_render2d.h"\n' + txt
            tiki_generic_old = (
                "    if (!ent->model || !xEntIsVisible(ent))\n"
                "    {\n"
                "        return;\n"
                "    }\n"
            )
            tiki_generic_new = (
                "    if (!ent->model || !xEntIsVisible(ent))\n"
                "    {\n"
                "        return;\n"
                "    }\n"
                "    if (psp_port_tiki_far_cull_active())\n"
                "    {\n"
                "        const xVec3& cp = globals.camera.mat.pos;\n"
                "        const xVec3& tp = ent->bound.box.center;\n"
                "        const F32 dx = tp.x - cp.x, dy = tp.y - cp.y, dz = tp.z - cp.z;\n"
                "        F32 far_alpha = 1.0f;\n"
                "        if (!psp_tiki_far_alpha(dx * dx + dy * dy + dz * dz, &far_alpha))\n"
                "            return;\n"
                "        if (far_alpha < 1.0f)\n"
                "        {\n"
                "            if (ent->model->Alpha > far_alpha) ent->model->Alpha = far_alpha;\n"
                "            xModelRender(ent->model);\n"
                "            return;\n"
                "        }\n"
                "    }\n"
            )
            tiki_lovey_old = (
                "    if (model == NULL || !xEntIsVisible(ent) || model->Flags & 0x400)\n"
                "        return;\n"
            )
            tiki_lovey_new = (
                "    if (model == NULL || !xEntIsVisible(ent) || model->Flags & 0x400)\n"
                "        return;\n"
                "    if (psp_port_tiki_far_cull_active() && model->Mat != NULL)\n"
                "    {\n"
                "        const xVec3& cp = globals.camera.mat.pos;\n"
                "        const RwV3d& tp = model->Mat->pos;\n"
                "        const F32 dx = tp.x - cp.x, dy = tp.y - cp.y, dz = tp.z - cp.z;\n"
                "        F32 far_alpha = 1.0f;\n"
                "        if (!psp_tiki_far_alpha(dx * dx + dy * dy + dz * dz, &far_alpha))\n"
                "            return;\n"
                "        if (far_alpha < 1.0f)\n"
                "        {\n"
                "            if (model->Alpha > far_alpha) model->Alpha = far_alpha;\n"
                "            for (xModelInstance* curr = model->Next; curr != NULL; curr = curr->Next)\n"
                "                curr->Alpha = model->Alpha;\n"
                "            xModelRender(model);\n"
                "            return;\n"
                "        }\n"
                "    }\n"
            )
            if txt.count(tiki_generic_old) != 1 or txt.count(tiki_lovey_old) != 1:
                raise ValueError("Expected one genericTikiRender and one loveyTikiRender anchor")
            txt = txt.replace(tiki_generic_old, tiki_generic_new, 1).replace(tiki_lovey_old, tiki_lovey_new, 1)
    txt = patch_shadows(rel_posix, txt)
    if rel_posix == "src/SB/Core/x/xShadowSimple.cpp" and "psp_clump_shadow_ray_nearest_hit" not in txt:
        txt = '#include "psp_clump_collide.h"\n' + txt
        old_sray = (
            "        unsigned char previous_filter = xClumpColl_FilterFlags;\n"
            "        xClumpColl_FilterFlags |= 8;\n"
            "        xClumpColl_ForAllIntersections(env->geom->jsp->colltree, &isx, shadowRayCB, cache);\n"
            "        xClumpColl_FilterFlags = previous_filter;"
        )
        new_sray = (
            "        const PspClumpShadowRayHit psp_sray = psp_clump_shadow_ray_nearest_hit<\n"
            "            xClumpCollBSPTree, xClumpCollBSPBranchNode, xClumpCollBSPTriangle>(\n"
            "            env->geom->jsp->colltree, (uint8_t)(xClumpColl_FilterFlags | 8u),\n"
            "            isx.t.line.start.x, isx.t.line.start.y, isx.t.line.start.z,\n"
            "            isx.t.line.end.x - isx.t.line.start.x,\n"
            "            isx.t.line.end.y - isx.t.line.start.y,\n"
            "            isx.t.line.end.z - isx.t.line.start.z,\n"
            "            0.0871557f);\n"
            "        if (psp_sray.hit && psp_sray.t < cache->envHeight)\n"
            "        {\n"
            "            cache->envHeight = psp_sray.t;\n"
            "            cache->poly.vert[0].x = psp_sray.v[0].x; cache->poly.vert[0].y = psp_sray.v[0].y; cache->poly.vert[0].z = psp_sray.v[0].z;\n"
            "            cache->poly.vert[1].x = psp_sray.v[1].x; cache->poly.vert[1].y = psp_sray.v[1].y; cache->poly.vert[1].z = psp_sray.v[1].z;\n"
            "            cache->poly.vert[2].x = psp_sray.v[2].x; cache->poly.vert[2].y = psp_sray.v[2].y; cache->poly.vert[2].z = psp_sray.v[2].z;\n"
            "            cache->poly.norm.x = psp_sray.normal.x; cache->poly.norm.y = psp_sray.normal.y; cache->poly.norm.z = psp_sray.normal.z;\n"
            "        }"
        )
        if txt.count(old_sray) != 1:
            raise ValueError("Expected one xShadowSimple_SceneCollide JSP ray anchor")
        txt = txt.replace(old_sray, new_sray, 1)
    return txt


def stage_tree(source: pathlib.Path, stage: pathlib.Path) -> dict[str, pathlib.Path]:
    src_copy = stage / "sb_src"
    inc_copy = stage / "sb_inc"
    alias_dir = stage / "case_aliases"
    port_copy = stage / "port"
    stage.mkdir(parents=True, exist_ok=True)

    def copy_norm_dir(src_dir: pathlib.Path, dst_dir: pathlib.Path, rel_prefix: str, exts: set[str]) -> None:
        expected: set[pathlib.Path] = set()
        for p in sorted(src_dir.rglob("*")):
            if p.is_file() and p.suffix.lower() in exts:
                rel = p.relative_to(src_dir)
                out = dst_dir / rel
                expected.add(out)
                txt = p.read_text(encoding="utf-8", errors="ignore")
                txt = normalize_source_text(f"{rel_prefix}/{rel.as_posix()}", txt)
                write_if_changed(out, txt)
        if dst_dir.is_dir():
            for existing in list(dst_dir.rglob("*")):
                if existing.is_file() and existing not in expected:
                    existing.unlink()

    copy_norm_dir(source / "src" / "SB" / "Core" / "x", src_copy / "SB" / "Core" / "x", "src/SB/Core/x", {".cpp", ".h", ".hpp", ".inl"})
    copy_norm_dir(source / "src" / "SB" / "Game", src_copy / "SB" / "Game", "src/SB/Game", {".cpp", ".h", ".hpp", ".inl"})
    copy_norm_dir(source / "src" / "SB" / "Core" / "gc", src_copy / "SB" / "Core" / "gc", "src/SB/Core/gc", {".h", ".hpp", ".inl"})
    copy_norm_dir(source / "include", inc_copy, "include", {".h", ".hpp", ".inl"})
    copy_norm_dir(source / "src" / "rwsdk", src_copy / "rwsdk", "src/rwsdk", {".h"})

    # Copy our clean src/port tree and src/platform/{platform.h,psp/platform.c}
    port_src = ROOT / "src" / "port"
    expected_port: set[pathlib.Path] = set()
    for p in sorted(port_src.rglob("*")):
        if p.is_file():
            dst = port_copy / p.relative_to(port_src)
            expected_port.add(dst)
            copy_file_if_changed(p, dst)
    extra_port_files = [
        (ROOT / "src" / "platform" / "platform.h", port_copy / "include" / "platform.h"),
        (ROOT / "src" / "platform" / "psp" / "psp_small_pool.h", port_copy / "include" / "psp_small_pool.h"),
        (ROOT / "src" / "platform" / "psp" / "psp_async_log.h", port_copy / "include" / "psp_async_log.h"),
        (ROOT / "src" / "platform" / "psp" / "platform.c", port_copy / "platform.c"),
        (ROOT / "src" / "core" / "view_clip.h", port_copy / "include" / "view_clip.h"),
        (ROOT / "src" / "core" / "view_clip.c", port_copy / "view_clip.c"),
    ]
    for src_f, dst_f in extra_port_files:
        expected_port.add(dst_f)
        copy_file_if_changed(src_f, dst_f)
    # Remove deleted/renamed files from staged port copy (H20).
    if port_copy.is_dir():
        for existing in list(port_copy.rglob("*")):
            if existing.is_file() and existing not in expected_port:
                existing.unlink()

    # Case-insensitive header aliases for Linux FS (e.g. xMath.h vs xmath.h)
    all_hdrs: dict[str, pathlib.Path] = {}
    for base in [
        src_copy / "SB" / "Core" / "x",
        src_copy / "SB" / "Core" / "gc",
        src_copy / "SB" / "Game",
        inc_copy,
        inc_copy / "rwsdk",
        src_copy / "rwsdk",
        port_copy / "Core" / "psp",
        port_copy / "include",
    ]:
        if base.is_dir():
            for p in base.rglob("*.h"):
                all_hdrs[p.name.lower()] = p

    for base in [src_copy / "SB" / "Core" / "x", src_copy / "SB" / "Game", src_copy / "SB" / "Core" / "gc"]:
        for p in base.rglob("*"):
            if p.is_file():
                for m in INC_RE.finditer(p.read_text(encoding="utf-8", errors="ignore")):
                    name = pathlib.PurePosixPath(m.group(2)).name
                    if name.lower() in all_hdrs and all_hdrs[name.lower()].name != name:
                        write_if_changed(alias_dir / name, f'#include "{all_hdrs[name.lower()]}"\n')

    return {
        "stage": stage,
        "sb_src": src_copy,
        "sb_inc": inc_copy,
        "aliases": alias_dir,
        "port": port_copy,
    }


def categorize_symbol(sym: str) -> str:
    base = sym.split("(")[0].strip()
    if base.startswith(("Rw", "Rp", "Rt", "_rw", "_rp", "RWSRCGLOBAL", "rw", "Rx")) or base == "AtomicDefaultRenderCallBack":
        return "RenderWare (Rw/Rp/Rt/Rx)"
    if re.match(r"^i[A-Z]", base) or base in ("isin", "icos", "itan", "giAnimScratch", "gRenderBuffer", "gRenderArr", "gLightWorld", "psGetMemoryFunctions", "null_func") or base.startswith(("ROMFont::", "iTRCDisk::", "ResetButton::", "iColor_tag::")):
        return "Core/psp (i*)"
    if base.startswith(("OS", "GX", "AX", "DVD", "PAD", "CARD", "VI", "AR", "AI", "MIX", "DB", "MTX", "PSMTX", "C_MTX", "__OS")):
        return "Dolphin SDK"
    if base.startswith(("Bink", "RAD")):
        return "Bink"
    if re.match(r"^[xz][A-Z_]", base) or base.startswith(("s_", "g_", "globals", "z", "x", "NPC", "xNPC", "zNPC")):
        return "SB (internal/other)"
    return "C/C++ runtime / other"


def include_flags(paths: dict[str, pathlib.Path]) -> list[str]:
    port = paths["port"]
    sb_src = paths["sb_src"]
    sb_inc = paths["sb_inc"]
    aliases = paths["aliases"]
    return [
        "-I", str(port / "include"),
        "-I", str(port / "Core" / "psp"),
        "-I", str(port / "rw"),
        "-I", str(aliases),
        "-I", str(sb_src / "SB" / "Core" / "x"),
        "-I", str(sb_src / "SB" / "Core" / "gc"),
        "-I", str(sb_src / "SB" / "Game"),
        "-I", str(sb_src / "SB"),
        "-I", str(sb_src),
        "-I", str(sb_inc),
        "-I", str(sb_inc / "rwsdk"),
        "-I", str(sb_src / "rwsdk"),
    ]


def compile_engine_tus(
    pspdev: pathlib.Path,
    paths: dict[str, pathlib.Path],
    mode: str,
    jobs: int,
    report_path: pathlib.Path | None,
    lto: bool = True,
) -> tuple[list[tuple[str, pathlib.Path]], list[tuple[str, str]]]:
    gxx = str(pspdev / "bin" / "psp-g++")
    use_lto = lto and mode == "release"
    nm = str(pspdev / "bin" / ("psp-gcc-nm" if use_lto else "psp-nm"))
    size_bin = str(pspdev / "bin" / "psp-size")

    sb_src = paths["sb_src"]
    obj_tag = f"{mode}-lto" if use_lto else mode
    obj_dir = paths["stage"] / "obj" / obj_tag / "sb"
    obj_dir.mkdir(parents=True, exist_ok=True)
    compat_h = paths["port"] / "include" / "psp_compat.h"
    i_flags = include_flags(paths)
    opt_flags = (
        ["-O2", "-fno-asynchronous-unwind-tables", "-fsingle-precision-constant", "-fno-math-errno",
         "-fno-trapping-math", "-fno-signed-zeros", "-freciprocal-math"] + (["-flto=auto"] if use_lto else [])
        if mode == "release"
        else ["-O0", "-fno-asynchronous-unwind-tables"]
    )
    lto_cold_engine_flags = (
        ["-Os", "-fno-asynchronous-unwind-tables", "-fsingle-precision-constant", "-fno-math-errno",
         "-fno-trapping-math", "-fno-signed-zeros", "-freciprocal-math", "-flto=auto"]
        if (use_lto and mode == "release")
        else opt_flags
    )
    hot_engine_names = {
        "xAnim.cpp", "xBound.cpp", "xCamera.cpp", "xClumpColl.cpp", "xCollide.cpp",
        "xCollideFast.cpp", "xEnt.cpp", "xEntMotion.cpp", "xFX.cpp", "xFont.cpp",
        "xHud.cpp", "xHudFontMeter.cpp", "xHudModel.cpp", "xHudText.cpp", "xHudUnitMeter.cpp",
        "xLightKit.cpp", "xMath3.cpp", "xModel.cpp", "xModelBucket.cpp", "xParEmitter.cpp",
        "xParGroup.cpp", "xParMgr.cpp", "xParSys.cpp", "xPTankPool.cpp", "xQuickCull.cpp",
        "xShadowSimple.cpp", "xSpacePartition.cpp", "xVec3.cpp",
        "zCamera.cpp", "zEnt.cpp", "zEntPickup.cpp", "zEntPlayer.cpp", "zEntSimpleObj.cpp",
        "zGrid.cpp", "zLight.cpp", "zNPCGlyph.cpp", "zNPCTypeCommon.cpp", "zPlatform.cpp",
        "zScene.cpp", "zUI.cpp",
    }

    cpps = sorted(
        list((sb_src / "SB" / "Core" / "x").glob("*.cpp"))
        + list((sb_src / "SB" / "Game").glob("*.cpp"))
    )

    # H19: hash all staged headers/inlines and compile flags so header or flag edits
    # invalidate cached engine objects automatically without requiring --clean.
    deps_h = hashlib.sha256()
    deps_h.update(repr((mode, use_lto, opt_flags, lto_cold_engine_flags, sorted(hot_engine_names))).encode("utf-8"))
    for hdr_root in (sb_src, paths["sb_inc"], paths["port"] / "include", paths["port"] / "Core" / "psp", paths["aliases"]):
        if hdr_root.is_dir():
            for hp in sorted(hdr_root.rglob("*")):
                if hp.is_file() and hp.suffix.lower() in {".h", ".hpp", ".inl"}:
                    deps_h.update(hp.relative_to(paths["stage"]).as_posix().encode("utf-8"))
                    deps_h.update(b"\0")
                    deps_h.update(hp.read_bytes())
                    deps_h.update(b"\0")
    deps_digest = deps_h.hexdigest()
    deps_stamp = obj_dir / "engine_deps.sha256"
    deps_unchanged = deps_stamp.is_file() and deps_stamp.read_text(encoding="utf-8").strip() == deps_digest

    def compile_one(cpp: pathlib.Path):
        obj = obj_dir / f"{cpp.parent.name}_{cpp.stem}.o"
        if deps_unchanged and obj.is_file() and obj.stat().st_mtime >= cpp.stat().st_mtime and obj.stat().st_mtime >= compat_h.stat().st_mtime:
            return (cpp.relative_to(sb_src).as_posix(), 0, "", obj)
        tu_opt_flags = (opt_flags if (not use_lto or cpp.name in hot_engine_names) else lto_cold_engine_flags)
        cmd = [
            gxx, "-c", str(cpp), "-o", str(obj),
            "-std=gnu++98", "-fpermissive", "-funsigned-char", "-fno-strict-aliasing",
            "-fno-exceptions", "-fno-rtti",
            "-w", *tu_opt_flags, "-G0",
            "-include", str(compat_h),
            *i_flags,
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        return (cpp.relative_to(sb_src).as_posix(), res.returncode, res.stderr, obj if res.returncode == 0 else None)

    ok: list[tuple[str, pathlib.Path]] = []
    fail: list[tuple[str, str]] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for rel, rc, err, obj in ex.map(compile_one, cpps):
            if rc == 0 and obj is not None:
                ok.append((rel, obj))
            else:
                elines = [l for l in err.splitlines() if "error:" in l or "fatal error:" in l]
                first = elines[0] if elines else (err.splitlines()[0] if err else "unknown")
                fail.append((rel, first))
    if not fail:
        deps_stamp.write_text(deps_digest, encoding="utf-8")

    core_ok = sum(1 for r, _ in ok if r.startswith("SB/Core/x/"))
    core_tot = sum(1 for c in cpps if "Core/x" in c.as_posix())
    game_ok = sum(1 for r, _ in ok if r.startswith("SB/Game/"))
    game_tot = sum(1 for c in cpps if "/Game/" in c.as_posix())

    size_totals = ""
    size_parsed: dict[str, int] = {}
    if ok and not use_lto:
        sz_out = subprocess.check_output([size_bin, "-t", *[str(o) for _, o in ok]], text=True, errors="ignore")
        size_totals = sz_out.splitlines()[-1].strip()
        parts = size_totals.split()
        if len(parts) >= 4:
            size_parsed = {
                "text_bytes": int(parts[0]),
                "data_bytes": int(parts[1]),
                "bss_bytes": int(parts[2]),
                "dec_bytes": int(parts[3]),
            }

    print(f"=== BFBB C++ ENGINE COMPILE ({mode}) ===")
    print(f"Compiled OK: {len(ok)} / {len(cpps)} ({100.0 * len(ok) / len(cpps):.1f}%)")
    print(f"  SB/Core/x: {core_ok} / {core_tot}")
    print(f"  SB/Game:   {game_ok} / {game_tot}")
    if size_parsed:
        print(
            f"MIPS ELF sections (engine TUs): .text={size_parsed['text_bytes']/1024:.1f} KiB, "
            f".data={size_parsed['data_bytes']/1024:.1f} KiB, .bss={size_parsed['bss_bytes']/1024:.1f} KiB, "
            f"total={size_parsed['dec_bytes']/1024/1024:.2f} MiB"
        )
    if fail:
        print("\nFailed TUs:")
        for rel, err in fail:
            print(f"  {rel}: {err}")

    if report_path is not None:
        undef: collections.Counter[str] = collections.Counter()
        defined: set[str] = set()
        for _, obj in ok:
            out = subprocess.check_output([nm, "-C", str(obj)], text=True, errors="ignore")
            for line in out.splitlines():
                sline = line.strip()
                if sline.startswith("U "):
                    undef[sline[2:].strip()] += 1
                else:
                    parts = sline.split(None, 2)
                    if len(parts) == 3 and parts[1] in ("T", "D", "B", "R", "W", "V", "G", "S", "C"):
                        defined.add(parts[2])
        ext_undef = {sym: cnt for sym, cnt in undef.items() if sym not in defined}
        cats: dict[str, list[tuple[int, str]]] = collections.defaultdict(list)
        for sym, cnt in ext_undef.items():
            cats[categorize_symbol(sym)].append((cnt, sym))

        print("\nUndefined external symbols by category:")
        for k, lst in sorted(cats.items(), key=lambda kv: -len(kv[1])):
            lst.sort(reverse=True)
            print(f"  {k:34s}: {len(lst):4d} unique")

        report = {
            "source": "external/bfbb-zcanann",
            "compiler": subprocess.check_output([gxx, "--version"], text=True).splitlines()[0],
            "total_files": len(cpps),
            "compiled_ok": len(ok),
            "failed": len(fail),
            "core_x_ok": core_ok,
            "core_x_total": core_tot,
            "game_ok": game_ok,
            "game_total": game_tot,
            "size_totals": size_totals,
            "size_parsed": size_parsed,
            "failed_files": [{"file": r, "first_error": e[:260]} for r, e in fail],
            "undefined_symbols_summary": {
                k: {
                    "count": len(v),
                    "all_symbols": [sym for _, sym in sorted(v, reverse=True)],
                }
                for k, v in sorted(cats.items(), key=lambda kv: -len(kv[1]))
            },
        }
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(f"Saved symbol report to {report_path}")

    return ok, fail


def read_sfo_title(sfo: bytes) -> str | None:
    """Extract UTF-8 TITLE string from a PSP PARAM.SFO (PSF) blob."""
    if len(sfo) < 20 or sfo[:4] != b"\x00PSF":
        return None
    key_off, data_off, count = struct.unpack_from("<III", sfo, 8)
    for i in range(count):
        base = 20 + i * 16
        if base + 16 > len(sfo):
            break
        k_rel, _fmt, d_len, _d_max, d_rel = struct.unpack_from("<HHIII", sfo, base)
        k_pos = key_off + k_rel
        k_end = sfo.find(b"\x00", k_pos)
        if k_end < 0:
            continue
        if sfo[k_pos:k_end] == b"TITLE":
            d_pos = data_off + d_rel
            raw = sfo[d_pos:d_pos + d_len].split(b"\x00", 1)[0]
            return raw.decode("utf-8", errors="replace")
    return None


def verify_pbp_and_elf(
    output: pathlib.Path,
    target: str = "bfbb-port",
    xmb_dir: pathlib.Path | None = None,
) -> dict[str, object]:
    pbp = (output / "EBOOT.PBP").read_bytes()
    if len(pbp) < 40 or pbp[:4] != b"\0PBP":
        raise ValueError("Invalid EBOOT.PBP header")
    offsets = struct.unpack_from("<8I", pbp, 8)
    if offsets[0] != 40 or list(offsets) != sorted(offsets) or offsets[-1] > len(pbp):
        raise ValueError("Invalid EBOOT.PBP section offsets")
    if pbp[offsets[6]:offsets[7]] != (output / f"{target}.prx").read_bytes():
        raise ValueError("DATA.PSP does not match PRX")
    sfo_bytes = (output / "PARAM.SFO").read_bytes()
    if pbp[offsets[0]:offsets[1]] != sfo_bytes:
        raise ValueError("PARAM.SFO mismatch")

    xmb_sections: dict[str, int] = {}
    for idx, name in enumerate(XMB_SECTION_ORDER, start=1):
        sec = pbp[offsets[idx]:offsets[idx + 1]]
        if not sec:
            if xmb_dir is not None and (xmb_dir / name).is_file():
                raise ValueError(f"Expected XMB section {name} to be embedded in EBOOT.PBP")
            continue
        if xmb_dir is not None and (xmb_dir / name).is_file():
            if sec != (xmb_dir / name).read_bytes():
                raise ValueError(f"Embedded XMB section {name} does not match {xmb_dir / name}")
        if name in XMB_PNG_EXPECTED_DIMS:
            if len(sec) < 24 or sec[:8] != b"\x89PNG\r\n\x1a\n" or sec[12:16] != b"IHDR":
                raise ValueError(f"Embedded {name} is not a valid PNG")
            w, h = struct.unpack_from(">II", sec, 16)
            exp = XMB_PNG_EXPECTED_DIMS[name]
            if (w, h) != exp:
                raise ValueError(f"Embedded {name} dimensions {(w, h)} != {exp}")
        elif name == "ICON1.PMF":
            if len(sec) < 0x800 or sec[:8] != b"PSMF0014":
                raise ValueError("Embedded ICON1.PMF is not a valid PSMF0014 stream")
            if len(sec) > 512 * 1024:
                raise ValueError(f"Embedded ICON1.PMF size {len(sec)} exceeds 512 KiB PSP XMB limit")
        xmb_sections[name] = len(sec)

    elf = (output / f"{target}.elf").read_bytes()
    if len(elf) < 52 or elf[:6] != b"\x7fELF\x01\x01" or struct.unpack_from("<H", elf, 18)[0] != 8:
        raise ValueError("ELF is not ELF32 little-endian MIPS")
    return {
        "pbp_sections_match": True,
        "elf32_little_endian_mips": True,
        "sfo_title": read_sfo_title(sfo_bytes),
        "xmb_sections": xmb_sections,
    }


def link_port_eboot(
    pspdev: pathlib.Path,
    paths: dict[str, pathlib.Path],
    engine_objs: list[pathlib.Path],
    mode: str,
    cpu_mhz: int,
    jobs: int,
    scene_optimizations_default_on: bool = True,
    lto: bool = True,
    title: str | None = None,
    xmb_dir: pathlib.Path | None = DEFAULT_XMB_DIR,
) -> pathlib.Path:
    gcc = str(pspdev / "bin" / "psp-gcc")
    gxx = str(pspdev / "bin" / "psp-g++")
    use_lto = lto and mode == "release"
    ar = str(pspdev / "bin" / ("psp-gcc-ar" if use_lto else "psp-ar"))
    prxgen = str(pspdev / "bin" / "psp-prxgen")
    fixup = str(pspdev / "bin" / "psp-fixup-imports")
    mksfoex = str(pspdev / "bin" / "mksfoex")
    pack_pbp = str(pspdev / "bin" / "pack-pbp")
    size_bin = str(pspdev / "bin" / "psp-size")
    pspsdk = subprocess.check_output([str(pspdev / "bin" / "psp-config"), "--pspsdk-path"], text=True).strip()

    port = paths["port"]
    compat_h = port / "include" / "psp_compat.h"
    i_flags = include_flags(paths)
    psp_inc = ["-I", f"{pspsdk}/include", "-I", f"{pspdev}/psp/include"]
    lto_flags = ["-flto=auto"] if use_lto else []
    opt_flags = (
        ["-O2", "-fno-asynchronous-unwind-tables", "-fsingle-precision-constant", "-fno-math-errno",
         "-fno-trapping-math", "-fno-signed-zeros", "-freciprocal-math", *lto_flags]
        if mode == "release"
        else ["-O0", "-fno-asynchronous-unwind-tables"]
    )
    hot_opt_flags = (
        ["-O3", "-fno-asynchronous-unwind-tables", "-fsingle-precision-constant", "-fno-math-errno",
         "-fno-trapping-math", "-fno-signed-zeros", "-freciprocal-math", *lto_flags]
        if mode == "release"
        else ["-O0", "-fno-asynchronous-unwind-tables"]
    )
    cold_opt_flags = (
        ["-Os", "-fno-asynchronous-unwind-tables", "-fsingle-precision-constant", "-fno-math-errno",
         "-fno-trapping-math", "-fno-signed-zeros", "-freciprocal-math", *lto_flags]
        if mode == "release"
        else ["-O0", "-fno-asynchronous-unwind-tables"]
    )
    hot_port_files = {"rw/rw_gu.cpp", "rw/rw_collision.cpp", "Core/psp/iCollide.cpp", "Core/psp/iModel.cpp"}
    cold_port_files = {"rw/rw_stream.cpp", "rw/psp_quick_menu_gu.cpp", "Core/psp/isavegame.cpp", "Core/psp/iFMV.cpp", "Core/psp/psp_localization.cpp"}
    obj_tag = f"{mode}-lto" if use_lto else mode
    obj_dir = paths["stage"] / "obj" / obj_tag / "port"
    obj_dir.mkdir(parents=True, exist_ok=True)

    # Archive all 198 engine objects into libbfbb_engine.a
    engine_lib = paths["stage"] / "obj" / obj_tag / "libbfbb_engine.a"
    if engine_lib.exists():
        engine_lib.unlink()
    subprocess.run([ar, "rcs", str(engine_lib), *[str(o) for o in engine_objs]], check=True)

    # Compile platform.c and view_clip.c (C99)
    plat_c = port / "platform.c"
    plat_o = obj_dir / "platform.o"
    subprocess.run([
        gcc, "-c", str(plat_c), "-o", str(plat_o),
        "-std=c99", "-Wall", "-Wextra", "-G0", *opt_flags,
        f"-DBFBB_CPU_MHZ={cpu_mhz}", "-D_PSP_FW_VERSION=660",
        "-I", str(port / "include"), *psp_inc,
    ], check=True)

    clip_c = port / "view_clip.c"
    clip_o = obj_dir / "view_clip.o"
    subprocess.run([
        gcc, "-c", str(clip_c), "-o", str(clip_o),
        "-std=c99", "-Wall", "-Wextra", "-G0", *hot_opt_flags,
        "-I", str(port / "include"), *psp_inc,
    ], check=True)

    # Compile all port C++ files (psp_entry.cpp, Core/psp/*.cpp, rw/*.cpp)
    port_cpps = sorted([
        port / "psp_entry.cpp",
        *sorted((port / "Core" / "psp").glob("*.cpp")),
        *sorted((port / "rw").glob("*.cpp")),
    ])
    port_objs: list[pathlib.Path] = [plat_o, clip_o]

    def compile_port_cpp(cpp: pathlib.Path):
        rel = cpp.relative_to(port).as_posix()
        rel_key = rel.replace("/", "_")
        obj = obj_dir / f"{rel_key}.o"
        flags = hot_opt_flags if rel in hot_port_files else (cold_opt_flags if rel in cold_port_files else opt_flags)
        cmd = [
            gxx, "-c", str(cpp), "-o", str(obj),
            "-std=gnu++98", "-fpermissive", "-funsigned-char", "-fno-strict-aliasing",
            "-fno-exceptions", "-fno-rtti",
            "-G0", *flags,
            f"-DBFBB_CPU_MHZ={cpu_mhz}", "-D_PSP_FW_VERSION=660",
            "-include", str(compat_h),
            *i_flags, *psp_inc,
        ]
        if scene_optimizations_default_on and rel == "psp_entry.cpp":
            cmd.append("-DBFBB_SCENE_OPTIMIZATIONS_DEFAULT_ON")
        res = subprocess.run(cmd, capture_output=True, text=True)
        return (rel, res.returncode, res.stderr, obj)

    port_errors: list[str] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for rel, rc, err, obj in ex.map(compile_port_cpp, port_cpps):
            if rc != 0:
                print(f"ERROR compiling port/{rel}:\n{err}", file=sys.stderr)
                port_errors.append(rel)
            else:
                port_objs.append(obj)
    if port_errors:
        raise RuntimeError(f"Failed compiling port files: {', '.join(port_errors)}")

    link_dir = paths["stage"] / "out" / mode
    link_dir.mkdir(parents=True, exist_ok=True)
    elf_path = link_dir / "bfbb-port.elf"
    prx_path = link_dir / "bfbb-port.prx"
    sfo_path = link_dir / "PARAM.SFO"
    pbp_path = link_dir / "EBOOT.PBP"

    # Link PRX-ready ELF using exact PSPSDK build.mak order (so psp-fixup-imports succeeds cleanly)
    link_cmd = [
        gxx,
        *(["-flto=auto", "-O2", "-G0", "-fno-asynchronous-unwind-tables", "-fsingle-precision-constant", "-fno-math-errno", "-fno-trapping-math", "-fno-signed-zeros", "-freciprocal-math"] if use_lto else []),
        f"-L{pspdev}/psp/lib",
        f"-L{pspsdk}/lib",
        f"-specs={pspsdk}/lib/prxspecs",
        f"-Wl,-q,-T{pspsdk}/lib/linkfile.prx",
        "-Wl,-zmax-page-size=128",
        # Wrap calls from both the port and libpspgu/libpspgum; SDK stays read-only.
        "-Wl,--wrap=sceGuStart,--wrap=sceGuDrawArray,--wrap=sceGuGetMemory",
        "-Wl,--wrap=sceGuClear,--wrap=sceGuFinishId,--wrap=sceGeListUpdateStallAddr",
        "-Wl,--whole-archive",
        str(engine_lib),
        "-Wl,--no-whole-archive",
        *[str(o) for o in port_objs],
        f"{pspsdk}/lib/prxexports.o",
        "-lpspgum_vfpu", "-lpspvfpu", "-lpspgu", "-lpsppower", "-lpsprtc", "-lpspaudio", "-lpspjpeg", "-lm",
        "-lpspdebug", "-lpspdisplay", "-lpspge", "-lpspctrl",
        "-lpspsystemctrl_user", "-lpspkubridge",
        "-lpspnet", "-lpspnet_apctl",
        "-o", str(elf_path),
    ]
    res = subprocess.run(link_cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print("=== LINK ERRORS ===", file=sys.stderr)
        print(res.stderr, file=sys.stderr)
        raise RuntimeError("Link failed")

    fix_res = subprocess.run([fixup, str(elf_path)], capture_output=True, text=True, check=True)
    if fix_res.stderr.strip():
        print(fix_res.stderr, file=sys.stderr)
        if "could not fixup imports" in fix_res.stderr:
            raise RuntimeError("psp-fixup-imports failed: stubs out of order")
    subprocess.run([prxgen, str(elf_path), str(prx_path)], check=True)
    sfo_title = title if title is not None else DEFAULT_XMB_TITLE
    subprocess.run([mksfoex, "-d", "MEMSIZE=1", sfo_title, str(sfo_path)], check=True)

    # Stage optional XMB media into space-free link_dir before pack-pbp
    xmb_args: list[str] = []
    staged_xmb: dict[str, int] = {}
    for name in XMB_SECTION_ORDER:
        src_asset = (xmb_dir / name) if (xmb_dir is not None) else None
        if src_asset is not None and src_asset.is_file():
            dst_asset = link_dir / name
            copy_file_if_changed(src_asset, dst_asset)
            xmb_args.append(str(dst_asset))
            staged_xmb[name] = dst_asset.stat().st_size
        else:
            xmb_args.append("NULL")

    subprocess.run([
        pack_pbp, str(pbp_path), str(sfo_path),
        *xmb_args, str(prx_path), "NULL",
    ], check=True)

    # Copy outputs back to build/psp/port/<mode>/
    out_dir = DEFAULT_BUILD / mode
    out_dir.mkdir(parents=True, exist_ok=True)
    for name in ("bfbb-port.elf", "bfbb-port.prx", "PARAM.SFO", "EBOOT.PBP"):
        shutil.copy2(link_dir / name, out_dir / name)

    validation = verify_pbp_and_elf(out_dir, "bfbb-port", xmb_dir=xmb_dir if staged_xmb else None)
    sz_lines = subprocess.check_output([size_bin, str(out_dir / "bfbb-port.elf")], text=True).splitlines()
    elf_size = {}
    if len(sz_lines) >= 2:
        parts = sz_lines[1].split()
        if len(parts) >= 4:
            elf_size = {
                "text_bytes": int(parts[0]),
                "data_bytes": int(parts[1]),
                "bss_bytes": int(parts[2]),
                "dec_bytes": int(parts[3]),
            }

    info = {
        "app": "bfbb-port",
        "title": sfo_title,
        "mode": mode,
        "cpu_mhz": cpu_mhz,
        "lto": use_lto,
        "scene_optimizations_default_on": scene_optimizations_default_on,
        "xmb_media": staged_xmb,
        "clock_policy": "Preserve externally selected overclock; report SDK and ARK separately. ARK is a nominal report, not an independent PLL measurement.",
        "engine_tus": len(engine_objs),
        "port_objs": len(port_objs),
        "elf_size": elf_size,
        "validation": validation,
        "artifacts": {
            name: {
                "bytes": (out_dir / name).stat().st_size,
                "sha256": hashlib.sha256((out_dir / name).read_bytes()).hexdigest(),
            }
            for name in ("EBOOT.PBP", "bfbb-port.elf", "bfbb-port.prx")
        },
    }
    (out_dir / "build-info.json").write_text(json.dumps(info, indent=2) + "\n", encoding="utf-8")

    print(f"\n=== LINKED C++ EBOOT.PBP ({mode}) ===")
    print(f"Title: {sfo_title}")
    if staged_xmb:
        summary = ", ".join(f"{k}={v:,} B" for k, v in staged_xmb.items())
        print(f"XMB media: {summary}")
    if elf_size:
        print(
            f"Final ELF sections: .text={elf_size['text_bytes']/1024:.1f} KiB, "
            f".data={elf_size['data_bytes']/1024:.1f} KiB, .bss={elf_size['bss_bytes']/1024:.1f} KiB, "
            f"total={elf_size['dec_bytes']/1024/1024:.2f} MiB"
        )
    print(f"EBOOT.PBP: {out_dir / 'EBOOT.PBP'} ({(out_dir / 'EBOOT.PBP').stat().st_size:,} bytes)")
    return out_dir


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Build native C++ BFBB PSP port.")
    parser.add_argument("--mode", choices=("debug", "release"), default="release")
    parser.add_argument("--cpu-mhz", type=int, choices=(333, 383), default=333)
    parser.add_argument("--title", default=DEFAULT_XMB_TITLE, help=f"PARAM.SFO game title (default: {DEFAULT_XMB_TITLE!r}).")
    parser.add_argument("--xmb-dir", type=pathlib.Path, default=DEFAULT_XMB_DIR,
                        help="Directory containing optional XMB assets (ICON0.PNG, ICON1.PMF, PIC0.PNG, PIC1.PNG, SND0.AT3).")
    parser.add_argument("--no-xmb", action="store_true", help="Do not embed XMB media even if present in --xmb-dir.")
    parser.add_argument("--scene-optimizations-default-on", action=argparse.BooleanOptionalAction, default=True,
                        help="Enable grouped JSP culling, early prop LOD and subpixel prop culling by default (default: enabled; --no-scene-optimizations-default-on to disable).")
    parser.add_argument("--lto", action=argparse.BooleanOptionalAction, default=True,
                        help="Enable split -flto=auto whole-program LTO in release builds (default: enabled; --no-lto to disable).")
    parser.add_argument("--compile-only", action="store_true", help="Only compile all 198 engine TUs and dump symbol report.")
    parser.add_argument("--clean", action="store_true", help="Remove staged objects before compiling.")
    parser.add_argument("--jobs", type=int, default=max(1, min(8, os.cpu_count() or 4)))
    parser.add_argument("--wsl", action="store_true", help="Invoke under WSL Ubuntu from Windows.")
    parser.add_argument("--report", type=pathlib.Path, default=DEFAULT_PROBE_REPORT)
    args = parser.parse_args(argv)

    if args.wsl:
        if sys.platform != "win32":
            parser.error("--wsl is only valid on Windows")
        script = subprocess.check_output(
            ["wsl", "-d", "Ubuntu", "--", "wslpath", "-u", str(pathlib.Path(__file__).resolve())],
            text=True,
        ).strip()
        cmd = [
            "wsl", "-d", "Ubuntu", "--", "python3", script,
            "--mode", args.mode, "--cpu-mhz", str(args.cpu_mhz), "--jobs", str(args.jobs),
            "--title", args.title,
        ]
        if args.no_xmb:
            cmd.append("--no-xmb")
        elif args.xmb_dir != DEFAULT_XMB_DIR:
            wsl_xmb = subprocess.check_output(
                ["wsl", "-d", "Ubuntu", "--", "wslpath", "-u", str(args.xmb_dir.resolve())],
                text=True,
            ).strip()
            cmd += ["--xmb-dir", wsl_xmb]
        if args.compile_only:
            cmd.append("--compile-only")
        if args.clean:
            cmd.append("--clean")
        if args.scene_optimizations_default_on:
            cmd.append("--scene-optimizations-default-on")
        else:
            cmd.append("--no-scene-optimizations-default-on")
        if not args.lto:
            cmd.append("--no-lto")
        return subprocess.run(cmd, check=False).returncode

    pspdev = activate_local_toolchain()
    if args.clean and DEFAULT_STAGE.exists():
        shutil.rmtree(DEFAULT_STAGE, ignore_errors=True)

    paths = stage_tree(DEFAULT_SOURCE, DEFAULT_STAGE)
    ok, fail = compile_engine_tus(pspdev, paths, args.mode, args.jobs, args.report if args.compile_only else None, lto=args.lto)
    if fail:
        return 1
    if args.compile_only:
        return 0
    xmb_dir = None if args.no_xmb else args.xmb_dir
    link_port_eboot(pspdev, paths, [obj for _, obj in ok], args.mode, args.cpu_mhz, args.jobs,
                    scene_optimizations_default_on=args.scene_optimizations_default_on, lto=args.lto,
                    title=args.title, xmb_dir=xmb_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
