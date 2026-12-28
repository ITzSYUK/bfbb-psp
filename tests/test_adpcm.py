"""Exercise the actual PSP ADPCM decoder on known SPU frames and invalid data."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class AdpcmTests(unittest.TestCase):
    def test_engine_sound_bridge_stereo_offsets_pause_and_stripped_dialogue(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            include = Path(tmp)
            for name in ("iSnd.h", "xSnd.h", "xJaw.h", "xpkrsvc.h", "xstransvc.h", "platform.h"):
                (include / name).write_text("#pragma once\n")
            exe = include / "bridge"
            subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                            "-fsanitize=address,undefined", "-I", str(include),
                            "-I", str(ROOT / "src/port/include"),
                            str(ROOT / "tests/cpp/sound_bridge.cpp"), "-o", str(exe)],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(exe)], check=True, capture_output=True, text=True)

    def test_real_mixer_lifecycle_limits_pause_and_loop(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        with tempfile.TemporaryDirectory() as tmp:
            include = Path(tmp)
            for name in ("pspkernel.h", "pspaudio.h", "pspiofilemgr.h", "platform.h"):
                (include / name).write_text("#pragma once\n")
            exe = include / "mixer"
            subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra",
                            "-fsanitize=address,undefined", "-I", str(include),
                            "-I", str(ROOT / "src/port/include"),
                            str(ROOT / "tests/cpp/audio_mixer.cpp"), "-o", str(exe)],
                           check=True, capture_output=True, text=True)
            result = subprocess.run([str(exe)], cwd=tmp, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_decode_vectors_and_history(self):
        if not shutil.which("g++"):
            self.skipTest("Host g++ unavailable; run in WSL")
        fixture = r'''
#include "psp_adpcm.h"
#include <assert.h>
#include <string.h>
int main() {
    psp_audio::Adpcm d; d.reset();
    unsigned char b[16] = {}; int16_t out[28];
    assert(d.decode(b,out)); for(int i=0;i<28;i++) assert(out[i]==0);
    b[0]=12; for(int i=2;i<16;i++) b[i]=0x87;
    assert(d.decode(b,out));
    for(int i=0;i<28;i++) assert(out[i]==(i%2 ? -8 : 7));
    d.reset(); b[0]=0x1c; memset(b+2,0x11,14);
    assert(d.decode(b,out));
    // Filter 1 carries the previous decoded sample (60/64), rounded to nearest.
    const short expected[28]={1,2,3,4,5,6,7,8,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9,9};
    for(int i=0;i<28;i++) assert(out[i]==expected[i]);
    d.h1=32767; d.h2=-32768; b[0]=0x20; memset(b+2,0x77,14);
    assert(d.decode(b,out)); assert(out[0]==32767);
    d.h1=-32768; d.h2=32767; memset(b+2,0x88,14);
    assert(d.decode(b,out)); assert(out[0]==-32768);
    for(int filter=5;filter<16;filter++) { b[0]=filter<<4; assert(!d.decode(b,out)); }
    for(int shift=13;shift<16;shift++) { b[0]=shift; assert(!d.decode(b,out)); }
    d.reset(); assert(d.h1==0 && d.h2==0);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "adpcm.cpp"
            source.write_text(fixture)
            exe = Path(tmp) / "adpcm"
            subprocess.run(["g++", "-std=c++98", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-I", str(ROOT / "src/port/include"),
                            str(source), "-o", str(exe)], check=True, capture_output=True, text=True)
            subprocess.run([str(exe)], check=True, capture_output=True, text=True)

    def test_shared_clock_uses_microseconds(self):
        import re
        source = (ROOT / "src/port/Core/psp/iSystem.h").read_text()
        frequency = int(re.search(r"#define GET_BUS_FREQUENCY\(\) \((\d+)U\)", source)[1])
        # These are the unmodified zMenu/zSaveLoad tick-to-second equations.
        self.assertEqual(1_000_000 / (frequency >> 2), 1.0)
        self.assertEqual((frequency // 4) // 60, 16666)
