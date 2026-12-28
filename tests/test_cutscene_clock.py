"""Exercise the production cutscene clock against an independent audio timeline."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CutsceneClockTests(unittest.TestCase):
    def test_stalls_pause_resume_and_loaded_chunk_boundary(self):
        if not shutil.which('g++'):
            self.skipTest('Host G++ unavailable; run in WSL')
        source = (ROOT / 'src/port/Core/psp/iStubs.cpp').read_text()
        code = source[source.index('static bool s_csn_trace;'):
                      source.index('extern "C" int psp_cutscene_read_failed(')]
        fixture = r'''
#include <stdint.h>
#include <assert.h>
#include <math.h>
#include "psp_cutscene_clock.h"
typedef int S32; typedef float F32;
struct Chunk {float EndTime; unsigned ChunkIndex;};
struct Info {unsigned AssetID;};
struct xCutscene {struct Info* Info; Chunk* Play; Chunk* Stream;
 float Time,PlaybackSpeed; unsigned PlayIndex,Waiting,BadReadPause;};
static uint64_t now;
static unsigned generation;
uint64_t platform_time_us() {return now;}
unsigned platform_resume_generation() {return generation;}
void platform_log(const char*,...) {}
S32 xCutscene_Update(xCutscene* csn, F32 dt) {
 csn->Time += dt*csn->PlaybackSpeed; return 1;
}
'''
        main = r'''
int main() {
 Info info={1};Chunk play={100,0},stream={200,1};
 xCutscene scene={&info,&play,&stream,0,1,0,0,0};
 const unsigned intervals[]={16683,16683,615000,16683,16683,240000,16683};
 // Audio consumes real seconds independently of the physics/game dt cap.
 for(unsigned mode=0;mode<2;mode++) {
  s_csn_real_clock=mode!=0;s_csn_clock.reset();now=1000000;scene.Time=0;
  psp_cutscene_update(&scene,0);uint64_t audio_elapsed=0;
  for(unsigned i=0;i<sizeof(intervals)/sizeof(intervals[0]);i++) {
   now+=intervals[i];audio_elapsed+=intervals[i];
   float game_dt=intervals[i]>100000 ? .016666667f : intervals[i]*1e-6f;
   psp_cutscene_update(&scene,game_dt);
  }
  float error=fabsf(scene.Time-audio_elapsed*1e-6f);
  if(mode)assert(error<.000001f);else assert(error>.8f);
 }
 // Explicit pause or system sleep is not animation time.
 float before=scene.Time;psp_cutscene_clock_reset();now+=5000000;
 psp_cutscene_update(&scene,.1f);assert(scene.Time==before);
 now+=9000000;++generation;psp_cutscene_update(&scene,.1f);assert(scene.Time==before);
 // A stall cannot run an animation beyond the next loaded chunk. While the
 // read is pending it reaches only the current boundary for engine bad-pause.
 play.EndTime=1;stream.EndTime=2;scene.Time=.5f;now+=5000000;
 psp_cutscene_update(&scene,.1f);assert(scene.Time>=2 && scene.Time<2.0001f);
 scene.Time=.5f;scene.Waiting=1;now+=5000000;
 psp_cutscene_update(&scene,.1f);assert(scene.Time>=1 && scene.Time<1.0001f);
 // Frame clocks may reset backwards after emulator state restoration.
 before=scene.Time;now=1;psp_cutscene_update(&scene,.1f);assert(scene.Time==before);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp)/'clock.cpp', Path(tmp)/'clock'
            src.write_text(fixture+code+main)
            result = subprocess.run(['g++', '-std=c++98', '-O2', '-fsanitize=address,undefined',
                                     '-I', str(ROOT/'src/port/include'), str(src), '-o', str(exe)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
