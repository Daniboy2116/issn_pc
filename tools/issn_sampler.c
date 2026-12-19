/* Sampling profiler for a running issn-probe.exe (Windows): where each busy thread is, tagged with
 * the FPS of the moment. Read the result with tools/issn_sampler.py.
 *   clang -O2 tools/issn_sampler.c -o out/issn_sampler.exe -lwinmm -lpsapi
 *   out/issn_sampler.exe <seconds> <last_run.log> <output.txt>
 * Each sample suspends one thread for some tens of microseconds. Return addresses are found by scanning
 * the stack for values that follow a call instruction, so a caller chain can hold stale entries. */
#include <windows.h>
#include <mmsystem.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h>

#define GUEST_BASE 0x800000000ull
#define MAX_THREADS 512
#define STACK_WORDS 2048
#define MAX_FRAMES 20
#define BUSY 0.08 /* share of a core */

typedef struct { uint64_t base, size; uint8_t *bytes; } Code;
typedef struct { DWORD id; HANDLE handle; uint64_t cpu; int busy, seen; } Thread;
static Code code[2]; /* issn-probe, the game's image */
static Thread threads[MAX_THREADS];
static int thread_count;

static int after_call(uint64_t address)
{
    for (int i = 0; i < 2; ++i) {
        const uint64_t at = address - code[i].base;
        if (!code[i].bytes || address < code[i].base + 8 || at >= code[i].size) continue;
        const uint8_t *b = code[i].bytes + at;
        if (b[-5] == 0xE8) return 1;
        for (int n = 2; n <= 7; ++n)
            if (b[-n] == 0xFF && (b[-n + 1] & 0x38) == 0x10) return 1;
        return 0;
    }
    return 0;
}

static void load_code(HANDLE process, Code *c, uint64_t base, uint64_t size)
{
    c->base = base;
    c->size = size;
    c->bytes = calloc(1, size);
    for (uint64_t at = 0; c->bytes && at < size; at += 4096) /* unreadable pages stay zero */
        ReadProcessMemory(process, (void *)(base + at), c->bytes + at, min(4096, size - at), NULL);
}

static void refresh_threads(DWORD pid, double elapsed, FILE *out)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry = {.dwSize = sizeof(entry)};
    for (int i = 0; i < thread_count; ++i) threads[i].seen = 0;
    for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != pid) continue;
        int i = 0;
        while (i < thread_count && threads[i].id != entry.th32ThreadID) ++i;
        if (i == thread_count) {
            if (thread_count == MAX_THREADS) continue;
            HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                  entry.th32ThreadID);
            if (!h) continue;
            threads[thread_count++] = (Thread){.id = entry.th32ThreadID, .handle = h};
            PWSTR name = NULL;
            if (SUCCEEDED(GetThreadDescription(h, &name)))
                fprintf(out, "T %lu %ls\n", entry.th32ThreadID, name && *name ? name : L"?");
            LocalFree(name);
        }
        threads[i].seen = 1;
        FILETIME created, exited, kernel, user;
        if (!GetThreadTimes(threads[i].handle, &created, &exited, &kernel, &user)) continue;
        const uint64_t cpu = ((uint64_t)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime) +
                             ((uint64_t)user.dwHighDateTime << 32 | user.dwLowDateTime);
        const double share = elapsed > 0 && threads[i].cpu ? (cpu - threads[i].cpu) / 1e7 / elapsed : 0;
        threads[i].busy = share > BUSY;
        if (threads[i].busy) fprintf(out, "C %lu %.3f\n", threads[i].id, share);
        threads[i].cpu = cpu;
    }
    CloseHandle(snapshot);
    for (int i = 0; i < thread_count;)
        if (threads[i].seen) ++i;
        else { CloseHandle(threads[i].handle); threads[i] = threads[--thread_count]; }
}

static void sample(HANDLE process, const Thread *t, unsigned ms, FILE *out)
{
    static uint64_t stack[STACK_WORDS];
    _Alignas(16) CONTEXT context;
    context.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(t->handle) == (DWORD)-1) return;
    const BOOL ok = GetThreadContext(t->handle, &context);
    SIZE_T got = 0;
    if (ok) {
        ReadProcessMemory(process, (void *)context.Rsp, stack, sizeof(stack), &got);
        if (!got) /* near the top of the stack */
            ReadProcessMemory(process, (void *)context.Rsp, stack, 4096 - (context.Rsp & 4095), &got);
    }
    ResumeThread(t->handle); /* nothing between the two may block or allocate */
    if (!ok) return;
    /* Inside a page fault: its EXCEPTION_RECORD is on the stack (code, address, 2, read/write, target). */
    for (size_t i = 0; i + 6 <= got / 8; ++i)
        if ((uint32_t)stack[i] == 0xC0000005u && stack[i + 1] == 0 && (uint32_t)stack[i + 3] == 2 && stack[i + 4] <= 1) {
            fprintf(out, "E %u %lu %llx %llu %llx\n", ms, t->id, (unsigned long long)stack[i + 2],
                    (unsigned long long)stack[i + 4], (unsigned long long)stack[i + 5]);
            break;
        }
    fprintf(out, "S %u %lu %llx", ms, t->id, (unsigned long long)context.Rip);
    int frames = 0;
    for (size_t i = 0; i < got / 8 && frames < MAX_FRAMES; ++i)
        if (after_call(stack[i])) { fprintf(out, " %llx", (unsigned long long)stack[i]); ++frames; }
    fputc('\n', out);
}

static double latest_fps(const char *path)
{
    static char text[65537];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    const long long size = _ftelli64(f);
    _fseeki64(f, size > 65536 ? size - 65536 : 0, SEEK_SET);
    text[fread(text, 1, 65536, f)] = 0;
    fclose(f);
    double fps = 0, value;
    for (char *p = text; (p = strstr(p, "Frame stats: ")); p += 13)
        if (sscanf(p + 13, "%lf FPS", &value) == 1) fps = value;
    return fps;
}

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "issn_sampler <seconds> <last_run.log> <output.txt>\n"); return 2; }
    DWORD pid = 0;
    PROCESSENTRY32 entry = {.dwSize = sizeof(entry)};
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    for (BOOL ok = Process32First(snapshot, &entry); ok; ok = Process32Next(snapshot, &entry))
        if (!_stricmp(entry.szExeFile, "issn-probe.exe")) pid = entry.th32ProcessID;
    CloseHandle(snapshot);
    HANDLE process = pid ? OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE, FALSE, pid) : NULL;
    if (!process) { fprintf(stderr, "issn-probe.exe is not running (or cannot be opened)\n"); return 1; }
    FILE *out = fopen(argv[3], "w");
    if (!out) { perror(argv[3]); return 1; }
    HMODULE modules[1024];
    DWORD bytes = 0;
    EnumProcessModules(process, modules, sizeof(modules), &bytes);
    for (DWORD i = 0; i < min(bytes, sizeof(modules)) / sizeof(HMODULE); ++i) {
        MODULEINFO info;
        char name[MAX_PATH] = "?";
        if (!GetModuleInformation(process, modules[i], &info, sizeof(info))) continue;
        GetModuleBaseNameA(process, modules[i], name, sizeof(name));
        fprintf(out, "M %llx %lx %s\n", (unsigned long long)info.lpBaseOfDll, info.SizeOfImage, name);
        if (i == 0) load_code(process, &code[0], (uint64_t)info.lpBaseOfDll, info.SizeOfImage);
    }
    load_code(process, &code[1], GUEST_BASE, 32u << 20);
    timeBeginPeriod(1);
    const ULONGLONG start = GetTickCount64(), length = strtoull(argv[1], NULL, 10) * 1000;
    ULONGLONG last_refresh = start, last_fps = 0, now;
    refresh_threads(pid, 0, out);
    while ((now = GetTickCount64()) - start < length && WaitForSingleObject(process, 0) == WAIT_TIMEOUT) {
        if (now - last_refresh >= 1000) { refresh_threads(pid, (now - last_refresh) / 1000.0, out); last_refresh = now; }
        if (now - last_fps >= 1000) {
            fprintf(out, "F %u %.1f\n", (unsigned)(now - start), latest_fps(argv[2]));
            last_fps = now;
        }
        for (int i = 0; i < thread_count; ++i)
            if (threads[i].busy) sample(process, &threads[i], (unsigned)(now - start), out);
        Sleep(9);
    }
    timeEndPeriod(1);
    fclose(out);
    return 0;
}
