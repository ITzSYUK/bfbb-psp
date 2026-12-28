static int callbacks;
static std::vector<int> callback_keys;
static void callback(tag_xFile* file)
{
    assert(current_tid == 1);
    S32 bytes = -1;
    auto status = iFileReadAsyncStatus(file->ps.asynckey, &bytes);
    assert(status == IFILE_RDSTAT_DONE || status == IFILE_RDSTAT_FAIL);
    ++callbacks;
    callback_keys.push_back(file->ps.asynckey);
}
template<class Predicate> static void wait_until(Predicate predicate)
{
    auto deadline = platform_time_us() + 3000000;
    while (!predicate()) { assert(platform_time_us() < deadline); sceKernelDelayThread(100); }
}
static IFILE_READSECTOR_STATUS finish(int key, int expected_bytes = -1)
{
    IFILE_READSECTOR_STATUS status = IFILE_RDSTAT_NOOP;
    wait_until([&]{
        status = iFileReadAsyncStatus(key, nullptr);
        return status != IFILE_RDSTAT_INPROG && status != IFILE_RDSTAT_QUEUED;
    });
    if (expected_bytes >= 0) { S32 bytes; iFileReadAsyncStatus(key, &bytes); assert(bytes == expected_bytes); }
    return status;
}
static tag_xFile open_file()
{
    tag_xFile file = {};
    assert(iFileOpen("input.bin", IFILE_OPEN_READ, &file) == 0);
    return file;
}
static void setup()
{
    FILE* out = fopen("input.bin", "wb"); assert(out);
    for (unsigned i = 0; i < 128 * 1024; ++i) fputc((i * 13 + i / 251) & 255, out);
    fclose(out);
    iFileInit();
}
static unsigned char expected(unsigned i) { return (i * 13 + i / 251) & 255; }
static void test_async()
{
    setup();
    auto file = open_file();
    unsigned char buf[64 * 1024] = {};
    block_reads = true;
    auto start = platform_time_us();
    int key = iFileReadAsync(&file, buf, sizeof(buf), callback, 0);
    assert(key > 0 && platform_time_us() - start < 100000 && callbacks == 0);
    wait_until([]{ return read_entered.load(); });
    S32 got;
    assert(iFileReadAsyncStatus(key, &got) == IFILE_RDSTAT_INPROG && got == 0);
    // Both polling and service remain nonblocking while the device is stalled.
    for (int i = 0; i < 1000; ++i) { iFileAsyncService(); assert(callbacks == 0); }
    release_reads();
    assert(finish(key, sizeof(buf)) == IFILE_RDSTAT_DONE && callbacks == 0);
    // A worker/foreign thread must never dispatch callbacks.
    std::thread wrong([]{ current_tid = 99; iFileAsyncService(); }); wrong.join();
    assert(callbacks == 0);
    iFileAsyncService(); iFileAsyncService(); assert(callbacks == 1);
    for (unsigned i = 0; i < sizeof(buf); ++i) assert(buf[i] == expected(i));
    assert(iFileSeek(&file, 7, IFILE_SEEK_CUR) == (S32)sizeof(buf) + 7);
    assert(iFileRead(&file, buf, 17) == 17 && buf[0] == expected(sizeof(buf) + 7));
    assert(iFileClose(&file) == 0);
    iFileExit(); assert(kernel.empty());
}
static void test_queue()
{
    setup(); auto file = open_file();
    unsigned char buffers[17][33] = {};
    int keys[16]; block_reads = true;
    for (int i = 0; i < 16; ++i) { keys[i] = iFileReadAsync(&file, buffers[i], 33, callback, i); assert(keys[i] > 0); }
    assert(iFileReadAsync(&file, buffers[16], 33, callback, 0) == -1);
    release_reads(); finish(keys[15]);
    // Completed callbacks reserve their slots until serviced.
    assert(iFileReadAsync(&file, buffers[16], 33, callback, 0) == -1);
    iFileAsyncService(); assert(callbacks == 16);
    for (int i = 0; i < 16; ++i) {
        assert(callback_keys[i] == keys[i]);
        for (int j = 0; j < 33; ++j) assert(buffers[i][j] == expected(i * 33 + j));
    }
    int key = iFileReadAsync(&file, buffers[16], 33, callback, 0);
    assert(key != keys[0]);
    S32 bytes = -1; assert(iFileReadAsyncStatus(keys[0], &bytes) == IFILE_RDSTAT_EXPIRED && bytes == 0);
    finish(key); iFileAsyncService(); assert(callbacks == 17);
    // No-callback requests also work and preserve the cursor.
    int zero = iFileReadAsync(&file, nullptr, 0, nullptr, 0);
    assert(finish(zero, 0) == IFILE_RDSTAT_DONE);
    assert(iFileReadAsync(&file, nullptr, 1, nullptr, 0) == -1);
    assert(iFileReadAsync(&file, buffers[0], 0xffffffffU, nullptr, 0) == -1);
    iFileClose(&file); iFileExit();
    iFileInit(); assert(iFileReadAsyncStatus(key, nullptr) == IFILE_RDSTAT_EXPIRED);
    file = open_file();
    int next = iFileReadAsync(&file, buffers[0], 1, nullptr, 0); assert(next != key);
    finish(next); iFileClose(&file); iFileExit(); assert(kernel.empty());
}
static void test_cancel(bool exit, bool global)
{
    setup(); auto file = open_file(); auto other = open_file();
    unsigned char* buf = new unsigned char[96 * 1024]();
    unsigned char queued[16] = {}, unrelated[8] = {};
    block_reads = true;
    int key = iFileReadAsync(&file, buf, 96 * 1024, callback, 0);
    wait_until([]{ return read_entered.load(); });
    int second = iFileReadAsync(&file, queued, sizeof(queued), callback, 0);
    int third = iFileReadAsync(&other, unrelated, sizeof(unrelated), callback, 0);
    // The device finishes its current system call after cancellation begins.
    std::thread releaser([]{ sceKernelDelayThread(30000); release_reads(); });
    auto start = platform_time_us();
    if (exit) iFileExit(); else if (global) iFileReadStop(); else iFileClose(&file);
    assert(platform_time_us() - start >= 20000);
    releaser.join();
    // Buffer may be freed immediately after the cancellation barrier.
    delete[] buf;
    assert(iFileReadAsyncStatus(key, nullptr) == IFILE_RDSTAT_EXPIRED);
    assert(iFileReadAsyncStatus(second, nullptr) == IFILE_RDSTAT_EXPIRED);
    for (auto c : queued) assert(c == 0);
    if (!exit && !global) { assert(finish(third) == IFILE_RDSTAT_DONE); iFileAsyncService(); assert(callbacks == 1); }
    else { iFileAsyncService(); assert(callbacks == 0); }
    assert(writes_after_close == 0);
    if (exit || global) iFileClose(&file);
    iFileClose(&other); iFileExit(); assert(kernel.empty());
}
static int reentrant_key;
static unsigned char reentrant_buffer[10];
static void reentrant(tag_xFile* file)
{
    callback(file);
    iFileAsyncService(); // Must not recurse or redeliver this callback.
    assert(iFileSeek(file, 100, IFILE_SEEK_SET) == 100);
    reentrant_key = iFileReadAsync(file, reentrant_buffer, 10, callback, 0);
    assert(reentrant_key > 0);
}
static void test_reentrant_and_drain()
{
    setup(); auto file = open_file(); unsigned char buf[10];
    block_reads = true;
    int key = iFileReadAsync(&file, buf, 10, reentrant, 0);
    wait_until([]{ return read_entered.load(); });
    std::thread releaser([]{ sceKernelDelayThread(20000); release_reads(); });
    // Seek waits for this read, then bases CUR on its completed offset exactly once.
    assert(iFileSeek(&file, 7, IFILE_SEEK_CUR) == 17);
    releaser.join(); assert(callbacks == 0);
    iFileAsyncService(); assert(callbacks == 1);
    finish(reentrant_key); iFileAsyncService(); assert(callbacks == 2);
    assert(reentrant_buffer[0] == expected(100));
    key = iFileReadAsync(&file, buf, 10, callback, 0); finish(key);
    iFileClose(&file); iFileAsyncService(); assert(callbacks == 2); // Suppress even completed callbacks.
    iFileExit(); assert(kernel.empty());
}
static void test_errors_and_resume()
{
    setup(); auto file = open_file(); unsigned char buf[64] = {};
    short_read_limit = 7;
    int partial = iFileReadAsync(&file, buf, sizeof(buf), callback, 0);
    assert(finish(partial, sizeof(buf)) == IFILE_RDSTAT_DONE); iFileAsyncService();
    for (unsigned i=0; i<sizeof(buf); ++i) assert(buf[i] == expected(i));
    short_read_limit = 0;
    callbacks = 0;
    assert(iFileSeek(&file, -7, IFILE_SEEK_END) == 128 * 1024 - 7);
    int key = iFileReadAsync(&file, buf, sizeof(buf), callback, 0);
    assert(finish(key, 7) == IFILE_RDSTAT_FAIL); iFileAsyncService();
    assert(callbacks == 1 && file.ps.offset == 128 * 1024);
    fail_read = true;
    key = iFileReadAsync(&file, buf, 10, callback, 0);
    assert(finish(key, 0) == IFILE_RDSTAT_FAIL); iFileAsyncService(); assert(callbacks == 2);
    fail_read = false;
    assert(iFileSeek(&file, 42, IFILE_SEEK_SET) == 42);
    power_suspended = true; unsigned before = io_reads;
    key = iFileReadAsync(&file, buf, 30, callback, 0);
    sceKernelDelayThread(10000); assert(io_reads == before);
    // Simulate firmware invalidation and immediate reuse of the descriptor number.
    int fd = file.ps.fd; assert(close(fd) == 0); reused_fd = fd;
    ++resume_generation; power_suspended = false;
    assert(finish(key, 30) == IFILE_RDSTAT_DONE); iFileAsyncService();
    assert(buf[0] == expected(42) && file.ps.fd == fd);
    assert(iFileRead(&file, buf, 1) == 1 && buf[0] == expected(72));
    ++resume_generation; fail_open = true;
    key = iFileReadAsync(&file, buf, 1, callback, 0);
    assert(finish(key, 0) == IFILE_RDSTAT_FAIL); iFileAsyncService(); fail_open = false;
    assert(iFileRead(&file, buf, 1) == 1 && buf[0] == expected(73));
    ++resume_generation; fail_seek = true;
    key = iFileReadAsync(&file, buf, 1, callback, 0);
    assert(finish(key, 0) == IFILE_RDSTAT_FAIL); iFileAsyncService(); fail_seek = false;
    assert(iFileRead(&file, buf, 1) == 1 && buf[0] == expected(74));
    suspend_in_read = true;
    key = iFileReadAsync(&file, buf, 12, callback, 0);
    wait_until([]{ return power_suspended.load(); });
    ++resume_generation; power_suspended = false;
    assert(finish(key, 12) == IFILE_RDSTAT_DONE); iFileAsyncService();
    assert(buf[0] == expected(75) && buf[11] == expected(86));
    iFileClose(&file); iFileExit(); assert(kernel.empty());
}
static void test_startup(int fault)
{
    if (fault == 5) fail_start = 1;
    else fail_kernel_create = fault;
    setup(); assert(kernel.empty());
    auto file = open_file(); unsigned char buf[10];
    assert(iFileReadAsync(&file, buf, 10, callback, 0) == -1);
    assert(iFileRead(&file, buf, 10) == 10); // Explicit synchronous API survives.
    iFileClose(&file); iFileExit();
    fail_kernel_create = fail_start = 0; iFileInit();
    file = open_file(); int key = iFileReadAsync(&file, buf, 10, callback, 0);
    assert(finish(key) == IFILE_RDSTAT_DONE); iFileAsyncService();
    iFileClose(&file); iFileExit(); assert(kernel.empty());
}
int main(int argc, char** argv)
{
    assert(argc == 2); std::string mode(argv[1]);
    if (mode == "async") test_async();
    else if (mode == "queue") test_queue();
    else if (mode == "close") test_cancel(false, false);
    else if (mode == "stop") test_cancel(false, true);
    else if (mode == "exit") test_cancel(true, true);
    else if (mode == "reentrant") test_reentrant_and_drain();
    else if (mode == "errors") test_errors_and_resume();
    else test_startup(atoi(argv[1]));
}
