"""Check the scene-load memory probe never retains its temporary allocation."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


class HeapProbeTests(unittest.TestCase):
    def test_largest_block_boundaries_and_release(self):
        if not shutil.which("gcc"):
            self.skipTest("Host GCC unavailable; run in WSL")
        root = Path(__file__).resolve().parents[1]
        source = (root / "src/platform/psp/platform.c").read_text()
        start = source.index("static size_t probe_largest_heap_block(void)")
        end = source.index("\nvoid platform_probe_heap", start)
        fixture = r'''
#include <stddef.h>
#include <assert.h>
static size_t capacity,live,attempts;
static char sentinel;
void* fake_malloc(size_t n) {
    ++attempts; assert(!live);
    if(n>capacity)return 0;
    live=n; return &sentinel;
}
void fake_free(void* p) { assert(p==&sentinel && live);live=0; }
#define malloc fake_malloc
#define free fake_free
'''
        main = r'''
int main() {
    size_t limits[]={0,4095,4096,8*1024*1024+123,33*1024*1024,64*1024*1024};
    for(unsigned i=0;i<6;++i) {
        capacity=limits[i]; attempts=0;
        size_t n=probe_largest_heap_block();
        assert(n==capacity/4096*4096);
        assert(!live && attempts<=15);
    }
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "probe.c"
            exe = Path(tmp) / "probe"
            src.write_text(fixture + source[start:end] + main)
            subprocess.run(["gcc", "-O2", "-std=c99", "-fsanitize=undefined", str(src), "-o", str(exe)],
                           check=True, capture_output=True)
            subprocess.run([str(exe)], check=True, capture_output=True)

    def test_real_malloc_probe_survives_optimized_build(self):
        if not sys.platform.startswith("linux") or not shutil.which("gcc"):
            self.skipTest("Requires Linux RLIMIT_AS and GCC; run in WSL")
        source = (Path(__file__).resolve().parents[1] / "src/platform/psp/platform.c").read_text()
        start = source.index("static size_t probe_largest_heap_block(void)")
        end = source.index("\nvoid platform_probe_heap", start)
        fixture = r'''
#include <stdlib.h>
#include <sys/resource.h>
#include <assert.h>
'''
        main = r'''
int main(void) {
    struct rlimit limit={32*1024*1024,32*1024*1024};
    assert(setrlimit(RLIMIT_AS,&limit)==0);
    size_t largest=probe_largest_heap_block();
    assert(largest>1024*1024 && largest<32*1024*1024);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "probe.c"
            exe = Path(tmp) / "probe"
            src.write_text(fixture + source[start:end] + main)
            subprocess.run(["gcc", "-O2", "-std=c99", str(src), "-o", str(exe)],
                           check=True, capture_output=True)
            subprocess.run([str(exe)], check=True, capture_output=True)
