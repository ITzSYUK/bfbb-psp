"""Exercise the same input replay parser and clock selection used on PSP."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class InputReplayTests(unittest.TestCase):
    def test_timing_loop_invalid_script_and_physical_takeover(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        source = (root / "src/platform/psp/platform.c").read_text()
        start = source.index("typedef struct { uint64_t duration;")
        end = source.index("static int exit_callback", start)
        fixture = r'''
#include "platform.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>
#define PSP_CTRL_START 8
#define PSP_CTRL_CROSS 0x4000
static uint64_t now;
uint64_t platform_time_us(void) { return now; }
void platform_log(const char* format,...) { (void)format; }
'''
        main = r'''
static void script(const char* text) { FILE* f=fopen("input-replay.csv","wb");assert(f);fputs(text,f);fclose(f); }
int main(void) {
    script("# loop=1\nduration_us,buttons,stick_x,stick_y\n100,0,0,0\n200,4000,127,-127\n100,0,0,0\n");
    now=1000; platform_input_replay_start();
    BfbbInput in={0}; apply_input_replay(&in);assert(in.buttons==0);
    now=1100; apply_input_replay(&in);assert(in.buttons==0x4000 && in.pressed==0x4000 && in.raw_stick_x==127 && in.raw_stick_y==-127);
    memset(&in,0,sizeof(in)); now=1300;apply_input_replay(&in);assert(in.buttons==0);
    memset(&in,0,sizeof(in)); now=1400;apply_input_replay(&in);assert(in.buttons==0x4000);
    memset(&in,0,sizeof(in)); in.raw_stick_x=40; now=1450;apply_input_replay(&in);assert(in.raw_stick_x==40 && replay_count==0);
    script("100,0,999,0\n");platform_input_replay_start();assert(replay_count==0);
    script("bad row\n");platform_input_replay_start();assert(replay_count==0);
    script("100,20,0,0\n");now=0;platform_input_replay_start();now=100;
    memset(&in,0,sizeof(in));apply_input_replay(&in);assert(in.buttons==0 && replay_count==0);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "replay.c"
            exe = Path(tmp) / "replay"
            src.write_text(fixture + source[start:end] + main)
            subprocess.run(["gcc", "-std=c99", "-fsanitize=undefined", "-I",
                            str(root / "src/platform"), str(src), "-o", str(exe)],
                           check=True, capture_output=True)
            result = subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
