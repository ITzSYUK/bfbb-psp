"""Exercise the real clock policy with independent SDK and ARK reports."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class ClockProfileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which("gcc"):
            raise unittest.SkipTest("Host GCC unavailable; run in WSL")
        source = (Path(__file__).resolve().parents[1] /
                  "src/platform/psp/platform.c").read_text()
        start = source.index("static int ark_clock_valid(")
        end = source.index("int platform_init(", start)
        fixture = r'''
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
static unsigned ark_speed = 333, ark_after = 393, ark_calls, sdk_calls;
static int sdk_cpu = 333, sdk_bus = 166, sdk_result;
static char logs[16384];
void platform_log(const char* text,...) {
    va_list args; va_start(args,text);
    size_t n = strlen(logs);
    vsnprintf(logs+n,sizeof(logs)-n,text,args); va_end(args);
    strcat(logs,"\n");
}
int scePowerGetCpuClockFrequencyInt(void) {return sdk_cpu;}
int scePowerGetBusClockFrequencyInt(void) {return sdk_bus;}
int scePowerSetClockFrequency(int pll,int cpu,int bus) {
    /* No profile may request an out-of-range SDK clock or reset an overclock. */
    assert(pll==333 && cpu==333 && bus==166 && sdk_cpu<=333);
    assert(!(ark_speed>333 && ark_speed<=493));
    ++sdk_calls;return sdk_result;
}
unsigned sctrlHENGetSpeed(void) {return ark_speed;}
void sctrlHENSetSpeed(int cpu,int bus) {
    assert(cpu==383 && bus==191 && ark_speed>0 && ark_speed<=333);
    ++ark_calls;ark_speed=ark_after;
}
'''
        main = r'''
int main(int argc,char** argv) {
    assert(argc==2);
    const char* scenario = argv[1];
    if (!strcmp(scenario,"external-ark")) ark_speed=393;
    else if (!strcmp(scenario,"external-higher")) ark_speed=433;
    else if (!strcmp(scenario,"external-max")) ark_speed=493;
    else if (!strcmp(scenario,"external-sdk")) {sdk_cpu=382;sdk_bus=191;}
    else if (!strcmp(scenario,"unavailable")) ark_speed=0x8002013au;
    else if (!strcmp(scenario,"invalid-zero")) ark_speed=0;
    else if (!strcmp(scenario,"invalid-large")) ark_speed=0xffffffffu;
    else if (!strcmp(scenario,"ark-no-op")) ark_after=333;
    else if (!strcmp(scenario,"ark-error-after")) ark_after=0x8002013au;
    else if (!strcmp(scenario,"sdk-error")) {ark_speed=0x8002013au;sdk_result=-1;}
    else assert(!strcmp(scenario,"request"));
    assert(platform_configure_clock()==sdk_result);
    if (!strncmp(scenario,"external-",9)) {
        assert(ark_calls==0 && sdk_calls==0);
        assert(strstr(logs,"retain active overclock"));
        if (strcmp(scenario,"external-sdk")) {
            assert(strstr(logs,"SDK_cpu=333 SDK_bus=166"));
            assert(strstr(logs,"source=ARK_overclock"));
        }
    } else if (!strcmp(scenario,"request")) {
#if BFBB_CPU_MHZ==383
        assert(ark_calls==1 && sdk_calls==0 && ark_speed==393);
        assert(strstr(logs,"ARK_reported_cpu=393"));
#else
        assert(ark_calls==0 && sdk_calls==1 && ark_speed==333);
#endif
    } else if (!strcmp(scenario,"ark-error-after") && BFBB_CPU_MHZ==383) {
        assert(ark_calls==1 && sdk_calls==0);
        assert(strstr(logs,"ARK result unknown after request"));
    } else if (!strcmp(scenario,"ark-no-op") || !strcmp(scenario,"ark-error-after")) {
        assert(ark_calls==(BFBB_CPU_MHZ==383) && sdk_calls==1);
        if (BFBB_CPU_MHZ==383) assert(strstr(logs,"383 profile NOT confirmed"));
    } else {
        assert(ark_calls==0 && sdk_calls==1);
        assert(strstr(logs,"source=SDK_only"));
    }
    return 0;
}
'''
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        path = Path(cls.tmp.name) / "clock.c"
        path.write_text(fixture + source[start:end] + main)
        cls.executables = []
        for mhz in (333, 383):
            exe = Path(cls.tmp.name) / f"clock-{mhz}"
            subprocess.run(["gcc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=undefined", f"-DBFBB_CPU_MHZ={mhz}",
                            str(path), "-o", str(exe)], check=True, capture_output=True)
            cls.executables.append(exe)

    def run_scenario(self, scenario):
        for exe in self.executables:
            with self.subTest(profile=exe.name):
                subprocess.run([str(exe), scenario], check=True, capture_output=True)

    def test_external_ark_overclock_survives_stale_sdk_333(self):
        self.run_scenario("external-ark")

    def test_higher_external_overclock_is_not_reapplied_or_lowered(self):
        self.run_scenario("external-higher")

    def test_maximum_ark_nominal_report_is_preserved(self):
        self.run_scenario("external-max")

    def test_active_sdk_override_is_preserved(self):
        self.run_scenario("external-sdk")

    def test_request_uses_ark_and_accepts_its_nominal_393(self):
        self.run_scenario("request")

    def test_unavailable_ark_import_never_calls_setter(self):
        self.run_scenario("unavailable")

    def test_zero_ark_result_is_unavailable(self):
        self.run_scenario("invalid-zero")

    def test_unsigned_error_is_not_an_overclock(self):
        self.run_scenario("invalid-large")

    def test_successful_no_op_does_not_confirm_383(self):
        self.run_scenario("ark-no-op")

    def test_unknown_result_after_ark_request_does_not_risk_downclock(self):
        self.run_scenario("ark-error-after")

    def test_sdk_fallback_failure_is_propagated(self):
        self.run_scenario("sdk-error")
