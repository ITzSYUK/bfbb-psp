"""Exercise the production scoped GU depth fix, including negative cases."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LampGlowDepthTests(unittest.TestCase):
    def test_only_additive_lamp_glow_is_biased_and_scope_restores_depth(self):
        if not shutil.which("g++"):
            self.skipTest("Host G++ unavailable; run in WSL")
        source = (ROOT / "src/port/rw/rw_gu.cpp").read_text()
        routine = source[source.rindex("static unsigned int lamp_glow_depth_offset("):
                         source.index('__attribute__((noinline, cold, optimize("Os")))\nstatic void build_ordered_strips_v2_cold(')]
        code = r'''
#include <stdint.h>
#include <string.h>
#include <assert.h>
struct RwTexture {char name[32];};
enum {rwRENDERSTATEZTESTENABLE,rwRENDERSTATEZWRITEENABLE,
      rwRENDERSTATESRCBLEND,rwRENDERSTATEDESTBLEND};
enum {rwBLENDONE=2,rwBLENDSRCALPHA=5,rwBLENDINVSRCALPHA=6};
void* s_render_states[4];unsigned s_depth_offset,depth,commands;
void sceGuDepthOffset(unsigned v) {depth=v;++commands;}
void platform_log(const char*,...) {}
'''
        code += routine
        code += r'''
int main() {
 RwTexture blue={"light_glow_bc_blue"},orange={"light_glow_bc_orange"};
 RwTexture pole={"bus_stop"},other={"light_glow_dptron"};
 s_render_states[rwRENDERSTATEZTESTENABLE]=(void*)1;
 s_render_states[rwRENDERSTATESRCBLEND]=(void*)rwBLENDSRCALPHA;
 s_render_states[rwRENDERSTATEDESTBLEND]=(void*)rwBLENDONE;
 assert(lamp_glow_depth_offset(&blue)==8 && lamp_glow_depth_offset(&orange)==8);
 assert(!lamp_glow_depth_offset(0) && !lamp_glow_depth_offset(&pole));
 assert(!lamp_glow_depth_offset(&other));
 // The next opaque/material pass must never inherit the lamp's Z offset.
 for(int i=0;i<2;++i) {
  const PspLampDepthScope outer(i ? &orange : &blue);
  assert(depth==8 && s_depth_offset==8);
  {const PspLampDepthScope ordinary(&pole);assert(!depth);}
  assert(depth==8);
  continue; // Exercise the real renderer's fast-path exit from a mesh.
 }
 assert(!depth && !s_depth_offset && commands==8);
 unsigned before=commands;
 {const PspLampDepthScope ordinary(&pole);}
 assert(commands==before);
 s_render_states[rwRENDERSTATEZWRITEENABLE]=(void*)1;
 assert(!lamp_glow_depth_offset(&blue));
 s_render_states[rwRENDERSTATEZWRITEENABLE]=0;
 s_render_states[rwRENDERSTATEZTESTENABLE]=0;
 assert(!lamp_glow_depth_offset(&blue));
 s_render_states[rwRENDERSTATEZTESTENABLE]=(void*)1;
 s_render_states[rwRENDERSTATEDESTBLEND]=(void*)rwBLENDINVSRCALPHA;
 assert(!lamp_glow_depth_offset(&blue));
 s_render_states[rwRENDERSTATEDESTBLEND]=(void*)rwBLENDONE;
 s_render_states[rwRENDERSTATESRCBLEND]=(void*)rwBLENDONE;
 assert(!lamp_glow_depth_offset(&blue));
 // +8 depth units with reversed GE Z corresponds to negative OpenGL NDC bias.
 assert(8.0/(-65535.0/2.0)<0.0);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, exe = Path(tmp) / "lamp.cpp", Path(tmp) / "lamp"
            path.write_text(code)
            result = subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                                     "-fsanitize=address,undefined", str(path), "-o", str(exe)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
