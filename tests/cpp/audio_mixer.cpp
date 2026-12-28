// Host stand-ins exercise the real PSP mixer without an audio device or threads.
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string.h>
#include <vector>
typedef int SceUID;
typedef unsigned SceSize;
typedef unsigned SceUInt;
#define PSP_THREAD_ATTR_USER 0
#define PSP_AUDIO_NEXT_CHANNEL -1
#define PSP_AUDIO_FORMAT_STEREO 0
#define PSP_AUDIO_VOLUME_MAX 32768
#define PSP_O_RDONLY O_RDONLY
#define PSP_SEEK_SET SEEK_SET
static int sem_next, sem_count[8], sem_alive;
static int channels_reserved, descriptors, open_calls, read_calls, thread_count, output_calls;
static std::vector<short> samples;
static uint64_t fake_us = 0;
static unsigned fake_resume, delays, fail_outputs, fail_reads, output_attempts;
static bool fake_suspended, fail_wait_thread, fake_ms_busy;
static int terminated_threads;
static int force_open_fd = -1;
extern "C" {
void platform_log(const char*, ...) {}
uint64_t platform_time_us(void) { fake_us += 10; return fake_us; }
int platform_power_suspended(void) { return fake_suspended; }
unsigned platform_resume_generation(void) { return fake_resume; }
void platform_fpu_thread_init(uint32_t*, uint32_t*) {}
void platform_ms_io_lock(void) {}
int platform_ms_io_trylock(void) { return fake_ms_busy ? 0 : 1; }
void platform_ms_io_unlock(void) {}
}
int sceKernelDelayThread(unsigned us) {
    ++delays; fake_us += us;
    if (fake_suspended) { fake_suspended=false; ++fake_resume; }
    return 0;
}
int sceKernelWaitSema(int id, int, void*) { assert(id > 0 && id < 8 && sem_count[id] == 1); --sem_count[id]; return 0; }
int sceKernelSignalSema(int id, int) { assert(id > 0 && id < 8 && sem_count[id] == 0); ++sem_count[id]; return 0; }
int sceKernelCreateSema(const char*, int, int init, int, void*) { int id = ++sem_next; assert(id < 8); sem_count[id] = init; ++sem_alive; return id; }
int sceKernelDeleteSema(int id) { assert(id > 0 && id < 8); sem_count[id] = 0; --sem_alive; return 0; }
int sceAudioChReserve(int, int, int) { assert(!channels_reserved); ++channels_reserved; return 1; }
int sceAudioChRelease(int) { --channels_reserved; return 0; }
int sceKernelCreateThread(const char*, int (*)(SceSize,void*), int, int, int, void*) { ++thread_count; return 1; }
int sceKernelStartThread(int, int, void*) { return 0; }
int sceKernelWaitThreadEnd(int, SceUInt* timeout) { assert(timeout && *timeout > 0); return fail_wait_thread ? -1 : 0; }
int sceKernelDeleteThread(int) { --thread_count; return 0; }
int sceKernelTerminateDeleteThread(int) { ++terminated_threads; --thread_count; return 0; }
int sceIoOpen(const char* p, int mode, int)
{
    // Lock discipline: never perform blocking Memory Stick open while cmd_sema (id=1) is held.
    assert(sem_count[1] == 1);
    int fd = ::open(p, mode);
    if (fd >= 0 && force_open_fd >= 0)
    {
        if (fd != force_open_fd)
        {
            assert(::dup2(fd, force_open_fd) == force_open_fd);
            ::close(fd);
            fd = force_open_fd;
        }
        force_open_fd = -1;
    }
    if (fd >= 0) { ++descriptors; ++open_calls; }
    return fd;
}
int sceIoRead(int fd, void* p, unsigned n)
{
    // Lock discipline: never perform blocking Memory Stick read while cmd_sema (id=1) is held.
    assert(sem_count[1] == 1);
    ++read_calls;
    if (fail_reads) { --fail_reads; return -1; }
    int got=(int)::read(fd, p, n);
    fake_us += 5000; // artificial device latency, independent of CPU work
    return got;
}
int sceIoLseek32(int fd, unsigned n, int from)
{
    assert(sem_count[1] == 1);
    return (int)::lseek(fd, n, from);
}
int sceIoClose(int fd) { int rc=::close(fd); if(rc==0)--descriptors; return rc; }
extern "C" int platform_ms_read_chunked(int fd, void* dst, size_t size) { return sceIoRead(fd, dst, (unsigned)size); }
extern "C" int platform_wait_ms_ready(unsigned) { return 1; }
extern "C" {
struct PspAudioMeJob;
struct PspMeStats;
void psp_me_configure(int) {}
void psp_me_configure_cpu_job(int) {}
int psp_me_is_cpu_job_mode(void) { return 0; }
int psp_me_init(void) { return 0; }
int psp_me_on_resume(void) { return 0; }
void psp_me_shutdown(void) {}
int psp_me_is_active(void) { return 0; }
int psp_me_run_audio_job(PspAudioMeJob*, uint32_t) { return 0; }
void psp_me_get_stats(PspMeStats* out) { if (out) memset(out, 0, sizeof(uint32_t) * 9 + sizeof(uint64_t) + sizeof(const char*)); }
}
int sceAudioOutputPannedBlocking(int, int, int, void* data);
#include "../../src/port/Core/psp/iAudio.cpp"
int sceAudioOutputPannedBlocking(int, int, int, void* data)
{
    ++output_attempts;
    if (fail_outputs) { --fail_outputs; return -1; }
    samples.insert(samples.end(), (short*)data, (short*)data + output_frames * 2);
    if (++output_calls == 3) running = false;
    return 0;
}
void render()
{
    samples.clear(); output_calls = 0; running = true; mixer(0, 0);
    assert(samples.size() == (size_t)(output_frames * 2 * 3));
}

// Optional local-data audit. No game assets are embedded in this fixture.
static int audit_catalog(const char* path)
{
    FILE* catalog = fopen(path, "r"); assert(catalog);
    assert(psp_audio_init());
    char archive[1024], id[32]; unsigned offset, size, rate, loop;
    while (fscanf(catalog, "%31s\t%1023[^\t]\t%u\t%u\t%u\t%u\n",
                  id, archive, &offset, &size, &rate, &loop) == 6)
    {
        psp_audio_clear();
        assert(psp_audio_play(0, archive, offset, size, rate, false, false));
        psp_audio_params(0, 1, 1, (float)rate / output_rate);
        const unsigned before = errors;
        unsigned outputs = 0, nonzero_samples = 0;
        // A full pass plus at most three output blocks. Intentional loops stay active.
        const unsigned limit = (unsigned)(((uint64_t)size * 28 * output_rate / 16 / rate) / output_frames) + 4;
        do {
            render(); outputs += 3;
            for (unsigned i = 0; i < samples.size(); ++i) nonzero_samples += samples[i] != 0;
        } while (psp_audio_active(0) && outputs < limit);
        assert(errors == before);
        assert(psp_audio_active(0) == (loop != 0));
        printf("%s\t%u\t%u\t%u\n", id, outputs, nonzero_samples, loop);
    }
    assert(feof(catalog)); fclose(catalog);
    psp_audio_exit(); return 0;
}

int main(int argc, char** argv)
{
    if (argc == 2) return audit_catalog(argv[1]);
    FILE* f = fopen("sample.vag", "wb"); assert(f);
    unsigned char frame[16]; memset(frame, 0x11, 16); frame[0] = 8; frame[1] = 0;
    for (int i = 0; i < 400; ++i) assert(fwrite(frame, 1, 16, f) == 16);
    fclose(f);

    assert(psp_audio_init()); assert(channels_reserved == 1 && thread_count == 1);

    // 1:2 fast path (22050 Hz) + pause/suspend + SFX RAM cache on second play.
    assert(psp_audio_play(0, "sample.vag", 0, 6400, 22050, false, false));
    psp_audio_params(0, 1, 0, 0.5f); render();
    for (unsigned i = 0; i < samples.size(); ++i) assert(samples[i] == (i % 2 ? 0 : 8));
    assert(psp_audio_active(0));
    assert(descriptors == 1 && open_calls == 1);

    psp_audio_pause(0, true);
    unsigned cursor = channels[0].cursor, phase = channels[0].phase;
    render(); for (unsigned i = 0; i < samples.size(); ++i) assert(samples[i] == 0);
    assert(channels[0].cursor == cursor && channels[0].phase == phase);

    psp_audio_pause(0, false); psp_audio_suspend(true); render();
    assert(channels[0].cursor == cursor); psp_audio_suspend(false);

    // Replaying the same <=16 KiB SFX hits the RAM cache with 0 extra sceIoOpen/sceIoRead calls.
    int reads_before = read_calls, opens_before = open_calls;
    assert(psp_audio_play(1, "sample.vag", 0, 6400, 44100, false, false));
    psp_audio_params(1, 0, 1, 1.0f);
    psp_audio_stop(0);
    render();
    assert(read_calls == reads_before && open_calls == opens_before && cache_hits == 1);
    for (unsigned i = 0; i < samples.size(); ++i) assert(samples[i] == (i % 2 ? 8 : 0));

    // General pitch resampler (non-1:1, non-1:2).
    assert(psp_audio_play(2, "sample.vag", 0, 6400, 33075, false, false));
    psp_audio_params(2, 1, 1, 0.75f);
    psp_audio_stop(1);
    render();
    for (unsigned i = 0; i < samples.size(); ++i) assert(samples[i] == 8);

    psp_audio_clear(); assert(!descriptors);

    // End, looping, shared archive FD reuse across mixer voices, and voice limit enforcement.
    assert(psp_audio_play(0, "sample.vag", 0, 16, 44100, false, false)); render();
    assert(!psp_audio_active(0));
    assert(descriptors == 1); // archive FD stays cached until psp_audio_clear()

    assert(psp_audio_play(0, "sample.vag", 0, 16, 44100, true, false)); render();
    assert(psp_audio_active(0));

    // Built-in PS2 SPU2 VAG loop flags (0x06 start .. 0x03 end+repeat) must loop even when
    // xSndPlay passes loop=false (e.g. Xylo_sneaky_loop / SB_slip_idle_loop), while 0x01 and 0x07 stop.
    {
        FILE* lf = fopen("vagloop.vag", "wb"); assert(lf);
        unsigned char b[16]; memset(b, 0x11, 16); b[0] = 8;
        b[1] = 6; assert(fwrite(b, 1, 16, lf) == 16); // loop start + repeat
        b[1] = 2; assert(fwrite(b, 1, 16, lf) == 16); // repeat
        b[1] = 3; assert(fwrite(b, 1, 16, lf) == 16); // loop end + repeat (48 bytes = 84 samples << 3 blocks)
        b[1] = 7; assert(fwrite(b, 1, 16, lf) == 16); // stop + mute (16 bytes at offset 48)
        fclose(lf);

        psp_audio_stop(0);
        assert(psp_audio_play(0, "vagloop.vag", 0, 48, 22050, false, false));
        psp_audio_params(0, 1, 1, 0.5f);
        render();
        assert(psp_audio_active(0)); // stayed active across 3*1024 mix frames (>36 loops!)
        assert(samples.back() == 8);

        psp_audio_stop(0);
        assert(psp_audio_play(0, "vagloop.vag", 48, 16, 22050, false, false));
        psp_audio_params(0, 1, 1, 0.5f);
        render();
        assert(!psp_audio_active(0)); // 0x07 must stop, not loop
        psp_audio_clear();
        assert(!descriptors);
        unlink("vagloop.vag");
    }

    assert(psp_audio_play(0, "sample.vag", 0, 16, 44100, true, false, 10)); render();
    assert(psp_audio_active(0));
    for (int i = 1; i < voice_limit; ++i) assert(psp_audio_play(i, "sample.vag", 0, 1600, 44100, true, false, 10));
    assert(!psp_audio_play(voice_limit, "sample.vag", 0, 1600, 44100, true, false, 0));
    assert(descriptors == 1); // all mixer voices share the single cached archive FD
    psp_audio_stop(3);
    assert(!psp_audio_play(3, "missing.vag", 0, 1600, 44100, false, false));
    assert(descriptors == 1);

    psp_audio_clear();
    // At saturation, preserve music/dialogue and replace the oldest lowest-priority
    // effect. Refused/failed requests must never silence the proposed victim.
    assert(psp_audio_play(0, "sample.vag", 0, 6400, 22050, true, false, 255, true));
    assert(psp_audio_play(1, "sample.vag", 0, 6400, 22050, true, false, 121, true));
    for (int i = 2; i < voice_limit; ++i)
        assert(psp_audio_play(i, "sample.vag", 0, 6400, 22050, true, false, 10));
    unsigned old_stolen = stolen;
    assert(!psp_audio_play(voice_limit, "sample.vag", 0, 6400, 22050, false, false, 9));
    assert(!psp_audio_play(voice_limit, "missing.vag", 0, 6400, 22050, false, false, 200));
    for (int i = 0; i < voice_limit; ++i) assert(psp_audio_active(i));
    assert(stolen == old_stolen);
    assert(psp_audio_play(voice_limit, "sample.vag", 0, 6400, 22050, true, false, 121));
    assert(!psp_audio_active(2) && psp_audio_active(0) && psp_audio_active(1));
    assert(stolen == old_stolen + 1);
    assert(psp_audio_play(voice_limit+1, "sample.vag", 0, 6400, 22050, true, false, 10));
    assert(!psp_audio_active(3) && psp_audio_active(voice_limit));
    render();
    assert(psp_audio_active(0) && psp_audio_active(1) && psp_audio_active(voice_limit) && psp_audio_active(voice_limit+1));
    int active_count = 0;
    for (int i = 0; i < 64; ++i) active_count += psp_audio_active(i);
    assert(active_count == voice_limit);
    psp_audio_clear();
    for (int i = 0; i < voice_limit; ++i)
        assert(psp_audio_play(i, "sample.vag", 0, 6400, 22050, true, false, 10, true));
    assert(!psp_audio_play(voice_limit, "sample.vag", 0, 6400, 22050, false, false, 255, true));
    for (int i = 0; i < voice_limit; ++i) assert(psp_audio_active(i));

    // A muted (zero-volume) unprotected voice must be evicted before any audible voice,
    // and a priority=0 out-of-range request must never evict an audible voice.
    psp_audio_clear();
    assert(psp_audio_play(0, "sample.vag", 0, 6400, 22050, true, false, 220)); // audible narrator stream
    assert(psp_audio_play(1, "sample.vag", 0, 6400, 22050, true, false, 128));
    psp_audio_params(1, 0.0f, 0.0f, 0.5f); // attenuated out of 3D range
    for (int i = 2; i < voice_limit; ++i)
        assert(psp_audio_play(i, "sample.vag", 0, 6400, 22050, true, false, 10));
    assert(!psp_audio_play(voice_limit, "sample.vag", 0, 6400, 22050, false, false, 0));
    assert(psp_audio_active(0));
    assert(psp_audio_play(voice_limit, "sample.vag", 0, 6400, 22050, true, false, 128));
    assert(psp_audio_active(0) && !psp_audio_active(1) && psp_audio_active(voice_limit));

    // GL01 regression: hit + explosion must survive an attack / shiny burst,
    // alongside music, narrator and ambience. The former 8-channel cap steals
    // the priority-0 explosion, then the priority-125 robot hit.
    psp_audio_clear();
    assert(psp_audio_play(0, "sample.vag", 0, 6400, 22050, true, false, 255, true));
    assert(psp_audio_play(1, "sample.vag", 0, 6400, 22050, false, false, 220, true));
    psp_audio_params(1, 0, 0, 0.5f); // protected speech also survives a category fade
    assert(psp_audio_play(2, "sample.vag", 0, 6400, 22050, true, false, 128));
    assert(psp_audio_play(6, "sample.vag", 0, 6400, 22050, false, false, 125)); // hit
    assert(psp_audio_play(7, "sample.vag", 0, 6400, 22050, false, false, 0)); // explosion
    for (int i = 8; i < 16; ++i)
        assert(psp_audio_play(i, "sample.vag", 0, 6400, 22050, false, false, 128));
    assert(psp_audio_active(6) && psp_audio_active(7) && psp_audio_active(1));
    render();
    assert(psp_audio_active(6) && psp_audio_active(7) && psp_audio_active(1));

    // A real suspend/resume reopens archive FDs and reserves output again while
    // preserving the same music voice and decoded/cache state.
    psp_audio_clear();
    assert(psp_audio_play(0, "sample.vag", 0, 6400, 22050, true, false, 255, true));
    psp_audio_params(0,1,1,0.5f);render();
    unsigned old_resumes=resume_recoveries, old_opens=archive_opens;
    fake_suspended=true;render();
    assert(!fake_suspended && resume_recoveries==old_resumes+1 && delays>0);
    assert(archive_opens==old_opens+1 && descriptors==1 && channels_reserved==1);
    assert(psp_audio_active(0));
    for(unsigned i=0;i<samples.size();++i)assert(samples[i]==8);

    // Simulate firmware invalidating an FD during sleep and reusing its number.
    // Recovery must not close that freshly opened FD.
    int stale_fd=archives[0].fd;
    sceIoClose(stale_fd);assert(descriptors==0);
    force_open_fd=stale_fd;
    fake_suspended=true;render();
    assert(archives[0].fd==stale_fd && fcntl(stale_fd,F_GETFD)>=0);
    assert(descriptors==1 && psp_audio_active(0));

    // An interrupted firmware output must retry the same PCM block instead of
    // killing the thread and rejecting every future SFX (Patrick/checkpoints).
    unsigned old_recoveries=output_recoveries, old_attempts=output_attempts;
    fail_outputs=2;render();
    assert(output_recoveries==old_recoveries+2 && output_attempts==old_attempts+5);
    assert(psp_audio_active(0) && channels_reserved==1);
    assert(psp_audio_play(1, "sample.vag", 0, 6400, 22050, true, false, 128));
    render();assert(psp_audio_active(0) && psp_audio_active(1));

    // DB02 regression: concurrent 38 KiB VAG-loop SFX (like 14x flies_loop) must
    // cache once in the 64 KiB/item slab (1 read total, 0 repeats), sleep while
    // out-of-range (left=right=0), and resume immediately when audible.
    {
        FILE* big = fopen("db02_flies.vag", "wb"); assert(big);
        unsigned char b[16]; memset(b, 0x11, 16); b[0] = 8;
        const int nframes = 2342; // 37472 bytes (exact DB02 flies_loop size)
        for (int fi = 0; fi < nframes; ++fi)
        {
            b[1] = (fi == 0) ? 6 : (fi == nframes - 1 ? 3 : 2);
            assert(fwrite(b, 1, 16, big) == 16);
        }
        fclose(big);

        psp_audio_clear();
        int r0 = read_calls;
        for (int s = 0; s < 8; ++s)
        {
            assert(psp_audio_play(s, "db02_flies.vag", 0, (unsigned)(nframes * 16), 22050, false, false, 0));
            psp_audio_params(s, 0.0f, 0.0f, 0.5f); // out of 3D range
        }
        render();
        // Exactly 1 read to populate sfx_slab; all 7 sibling voices deduplicate to 0 reads.
        assert(read_calls == r0 + 1);
        for (int s = 0; s < 8; ++s) assert(psp_audio_active(s));
        // Still silent -> 0 samples emitted and 0 further reads.
        for (unsigned i = 0; i < samples.size(); ++i) assert(samples[i] == 0);
        render();
        assert(read_calls == r0 + 1);
        // Move into range on slot 3 -> immediately audible from RAM cache with 0 reads.
        psp_audio_params(3, 1.0f, 1.0f, 0.5f);
        render();
        assert(read_calls == r0 + 1);
        assert(samples.back() == 8);
        psp_audio_clear();
        unlink("db02_flies.vag");
    }

    // Long 44.1 kHz music stream (>64 KiB) gets a 64 KiB rolling buffer and defers
    // opportunistic refills while Memory Stick I/O is busy (e.g. FrameWriter),
    // continuing cleanly without stalls or errors, then refilling once free.
    {
        FILE* mus = fopen("db02_music.vag", "wb"); assert(mus);
        unsigned char b[16]; memset(b, 0x11, 16); b[0] = 8; b[1] = 0;
        const int nframes = 10000; // 160000 bytes (>64 KiB)
        for (int fi = 0; fi < nframes; ++fi)
        {
            b[1] = (fi == nframes - 1) ? 3 : 0;
            assert(fwrite(b, 1, 16, mus) == 16);
        }
        fclose(mus);

        psp_audio_clear();
        unsigned err0 = errors;
        assert(psp_audio_play(0, "db02_music.vag", 0, (unsigned)(nframes * 16), 44100, true, false, 255, true));
        psp_audio_params(0, 1.0f, 1.0f, 1.0f);
        render(); // Initial 64 KiB read
        assert(channels[0].buf_cap == stream_buf_bytes);
        // Drain below 32 KiB low-water while simulating MS busy (FrameWriter holding lock).
        fake_ms_busy = true;
        int r_busy_start = read_calls;
        unsigned defers_before = ms_busy_defers;
        for (int k = 0; k < 10; ++k) render(); // 30 blocks (~35 KiB consumed -> drops below 32 KiB)
        assert(read_calls == r_busy_start);
        assert(ms_busy_defers > defers_before);
        assert(errors == err0 && psp_audio_active(0));
        assert(samples.back() == 8);
        // Release MS -> next block opportunistically refills 32 KiB.
        fake_ms_busy = false;
        render();
        assert(read_calls == r_busy_start + 1);
        assert(errors == err0 && psp_audio_active(0));
        psp_audio_clear();
        unlink("db02_music.vag");
    }

    // A stale Memory Stick descriptor is reopened and retried at the same offset.
    psp_audio_clear();unsigned old_errors=errors;
    fail_reads=1;
    assert(psp_audio_play(0, "sample.vag", 0, 6400, 22050, true, false));
    render();assert(fail_reads==0 && errors==old_errors && psp_audio_active(0));
    assert(descriptors==1);

    psp_audio_exit(); assert(!descriptors && !channels_reserved && !thread_count && !sem_alive);

    // Timeout during psp_audio_exit must force-terminate the stuck mixer thread
    // and close archive FDs without deadlocking on a held io_sema.
    sem_next = 0;
    assert(psp_audio_init());
    assert(psp_audio_play(0, "sample.vag", 0, 6400, 22050, true, false));
    assert(descriptors == 1);
    io_lock(); // Simulate mixer killed while holding io_sema.
    fail_wait_thread = true;
    psp_audio_exit();
    fail_wait_thread = false;
    assert(terminated_threads == 1 && !descriptors && !channels_reserved && !thread_count && !sem_alive);
    unlink("sample.vag");
}
