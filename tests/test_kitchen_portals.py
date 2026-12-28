"""Verify that the kitchen visibility test keeps aperture and wall edges."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class KitchenPortalTests(unittest.TestCase):
    def test_conservative_wall_and_aperture_bounds(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("Host G++ unavailable")
        source = r'''
#include <assert.h>
#include "psp_kitchen_portals.h"

int main()
{
    PspKitchenPortals portals = {};
    portals.begin(38.0f, 2.0f, 0.0f, 0.6f);
    assert(portals.active);

    // Both openings, and the space directly in front of the camera.
    assert(!portals.occludes(30.0f, 2.0f, 2.2f, 0, 0.25f));
    assert(!portals.occludes(32.0f, 2.0f, 8.0f, 0, 0.25f));
    assert(!portals.occludes(37.0f, 2.0f, 1.0f, 0, 0.25f));

    // Solid wall on each side, and wall above the opening.
    assert(portals.occludes(30.0f, 2.0f, -5.0f, 0, 0.25f));
    assert(portals.occludes(44.0f, 2.0f, 8.0f, 0, 0.25f));
    assert(portals.occludes(30.0f, 5.2f, 2.2f, 0, 0.25f));

    // Bounds that straddle the wall, an opening, or the end of the wall.
    assert(!portals.occludes(32.889f, 2.0f, -3.0f, 0, 0.5f));
    assert(!portals.occludes(30.0f, 2.0f, 0.65f, 0, 0.5f));
    assert(!portals.occludes(30.0f, 2.0f, -13.9f, 0, 0.65f));
    const float narrow[] = {0.1f, 0.3f, 0.15f};
    const float extends_into_opening[] = {0.1f, 0.3f, 3.0f};
    assert(portals.occludes(30.0f, 2.0f, -1.0f, narrow, 0.0f));
    assert(!portals.occludes(30.0f, 2.0f, -1.0f, extends_into_opening, 0.0f));

    portals.begin(38.0f, 2.0f, 0.0f, 7.0f);
    assert(!portals.active);
    portals.begin(32.0f, 2.0f, 0.0f, 0.6f);
    assert(!portals.active && !portals.occludes(30.0f, 2.0f, -5.0f, 0, 0.25f));
}
'''
        with tempfile.TemporaryDirectory() as directory:
            source_path = Path(directory) / "portal.cpp"
            executable = Path(directory) / "portal"
            source_path.write_text(source)
            subprocess.run(
                [compiler, "-std=c++98", "-Wall", "-Wextra", "-fsanitize=address,undefined",
                 "-fno-pie", "-no-pie", "-I", ROOT / "src/port/include", source_path, "-o", executable],
                check=True,
            )
            subprocess.run([executable], check=True)
