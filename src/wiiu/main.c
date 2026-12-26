#include "../data_win.h"
#include "../vm.h"
#include "../runner.h"
#include "../runner_keyboard.h"

#include "wiiu_file_system.h"
#include "wiiu_renderer.h"
#include "wiiu_audio_system.h"

#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/swap.h>
#include <coreinit/debug.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memheap.h>
#include <coreinit/memexpheap.h>
#include <coreinit/mutex.h>
#include <coreinit/systeminfo.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2r/buffer.h>
#include <gx2r/draw.h>
#include <padscore/kpad.h>
#include <padscore/wpad.h>
#include <proc_ui/procui.h>
#include <sysapp/launch.h>
#include <sysapp/switch.h>
#include <vpad/input.h>
#include <whb/gfx.h>
#include <whb/proc.h>
#include <whb/sdcard.h>
#include <whb/crash.h>
#include <whb/log.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int gBootLogFd = -1;
static OSTime gLoadingAnimationStartTime = 0;
static void bootLog(const char* message);
// Log writes started/finished. A difference on the stall screen means a thread
// is stuck writing to the SD card.
static uint32_t gDiagLogStarted;
static uint32_t gDiagLogFinished;

// During gameplay, log lines stay in memory: a write() or fsync() to the SD
// card hung the main thread once. They reach bootlog.txt on a clean exit or
// from the crash handler.
#define LOG_RING_LINES 1024u
#define LOG_RING_WIDTH 1024u
static char gLogRing[LOG_RING_LINES][LOG_RING_WIDTH];
static uint32_t gLogRingCount;
static uint32_t gLogBuffered;

static size_t logLineLength(const char* text) {
    size_t length = 0;
    while (length < LOG_RING_WIDTH - 1 && text[length] != '\0') ++length;
    return length;
}

static void logRingAdd(const char* message) {
    uint32_t n = __atomic_fetch_add(&gLogRingCount, 1, __ATOMIC_ACQ_REL);
    char* slot = gLogRing[n % LOG_RING_LINES];
    size_t length = logLineLength(message);
    memcpy(slot, message, length);
    slot[length] = '\0';
}

// Writes the buffered lines to bootlog.txt, oldest first, and empties the buffer.
static void logRingFlush(void) {
    uint32_t count = __atomic_exchange_n(&gLogRingCount, 0, __ATOMIC_ACQ_REL);
    if (gBootLogFd < 0 || count == 0) return;

    uint32_t first = count > LOG_RING_LINES ? count - LOG_RING_LINES : 0;
    char header[96];
    int length = snprintf(header, sizeof(header),
        "wiiu_log: buffered lines follow, %u older lines dropped\n", (unsigned) first);
    write(gBootLogFd, header, (size_t) length);
    for (uint32_t i = first; i < count; ++i) {
        const char* slot = gLogRing[i % LOG_RING_LINES];
        write(gBootLogFd, slot, logLineLength(slot));
        write(gBootLogFd, "\n", 1);
    }
    fsync(gBootLogFd);
}

// Debug-only progress counters. The audio callback never writes to disk.
static uint32_t gDiagFrame;
static int32_t gDiagRoom = -1;
static uint32_t gDiagAudioEntered;
static uint32_t gDiagAudioFinished;
static uint32_t gDiagStop;
static const char* gDiagStage = "startup";
static const char* gDiagAudioStage = "idle";
static int32_t gDiagDecodeSound = -1;
static uint32_t gDiagDecodeOffset, gDiagDecodeSize;
static int32_t gDiagLastEvent = -1;
static uint32_t gDiagLastInstance;
static uint32_t gDiagLastMemoryFrame;
static uint32_t gDiagAllocFailures, gDiagAllocFailureBytes;
static const char* gDiagAllocFailureKind = "none";
static uint32_t gDiagGpuWaitStarted, gDiagGpuWaitEnded, gDiagGpuWaitFailed;

// Only failed allocations reach this path; never write to SD from an audio callback.
void WiiUDiag_allocFailure(const char* kind, size_t bytes) {
    __atomic_store_n(&gDiagAllocFailureKind, kind, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiagAllocFailureBytes, (uint32_t) bytes, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gDiagAllocFailures, 1, __ATOMIC_RELEASE);
}

void WiiUDiag_stage(const char* stage);

void WiiUDiag_gpuWaitBegin(const char* stage) {
    WiiUDiag_stage(stage);
    __atomic_add_fetch(&gDiagGpuWaitStarted, 1, __ATOMIC_RELAXED);
}

void WiiUDiag_gpuWaitEnd(bool success) {
    if (!success) __atomic_add_fetch(&gDiagGpuWaitFailed, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gDiagGpuWaitEnded, 1, __ATOMIC_RELEASE);
}

// File operations. "save" is a write of game data; the counters are separate
// so a hang inside a save is unambiguous.
static uint32_t gDiagSaveStarted, gDiagSaveEnded, gDiagFsStarted, gDiagFsEnded;
static const char* gDiagFsOp = "none";
static const char* gDiagFsStepName = "";
static char gDiagFsPath[40];
static OSThread* gDiagMainThread;
extern volatile uint32_t gVMDiagProgress, gVMDiagOffset, gVMDiagDepth;
extern const char* volatile gVMDiagBuiltin;

void WiiUDiag_fsBegin(const char* op, const char* path) {
    snprintf(gDiagFsPath, sizeof(gDiagFsPath), "%s", path != NULL ? path : "");
    __atomic_store_n(&gDiagFsOp, op, __ATOMIC_RELEASE);
    __atomic_store_n(&gDiagFsStepName, "start", __ATOMIC_RELEASE);
    __atomic_add_fetch(strcmp(op, "save") == 0 ? &gDiagSaveStarted : &gDiagFsStarted, 1, __ATOMIC_RELEASE);
}

void WiiUDiag_fsStep(const char* step) {
    __atomic_store_n(&gDiagFsStepName, step, __ATOMIC_RELEASE);
}

void WiiUDiag_fsEnd(void) {
    const char* op = __atomic_load_n(&gDiagFsOp, __ATOMIC_ACQUIRE);
    __atomic_add_fetch(strcmp(op, "save") == 0 ? &gDiagSaveEnded : &gDiagFsEnded, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&gDiagFsStepName, "done", __ATOMIC_RELEASE);
}

// Return addresses on the main thread's stack, for addr2line with the .elf.
// Only reads inside that thread's own stack. Exact if the thread is waiting,
// possibly out of date if it is running.
static void diagStackTrace(const OSThread* thread, uint32_t out[8]) {
    memset(out, 0, 8 * sizeof(out[0]));
    if (thread == NULL) return;
    uintptr_t high = (uintptr_t) thread->stackStart, low = (uintptr_t) thread->stackEnd;
    uintptr_t sp = thread->context.gpr[1];
    out[0] = thread->context.srr0;
    out[1] = thread->context.lr;
    if (sp == 0 || low == 0 || high <= low + 8) return;
    for (int i = 2; i < 8; ++i) {
        if ((sp & 3) != 0 || sp < low || sp >= high - 8) return;
        uintptr_t next = *(const uint32_t*) sp;
        if (next <= sp || next >= high - 8 || (next & 3) != 0) return;
        out[i] = *(const uint32_t*) (next + 4);
        sp = next;
    }
}

// Last event started, not necessarily currently executing (nested events included).
void WiiUDiag_event(int32_t code, uint32_t instance) {
    __atomic_store_n(&gDiagLastInstance, instance, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiagLastEvent, code, __ATOMIC_RELEASE);
}

void WiiUDiag_audioStage(const char* stage) {
    __atomic_store_n(&gDiagAudioStage, stage, __ATOMIC_RELEASE);
}

void WiiUDiag_audioDecode(int32_t soundIndex, uint32_t offset, uint32_t size) {
    __atomic_store_n(&gDiagDecodeSound, soundIndex, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiagDecodeOffset, offset, __ATOMIC_RELAXED);
    __atomic_store_n(&gDiagDecodeSize, size, __ATOMIC_RELAXED);
}

void WiiUDiag_stage(const char* stage) {
    __atomic_store_n(&gDiagStage, stage, __ATOMIC_RELEASE);
}

// The crash handler may only cover the thread that registers it, so the audio
// thread registers it too. 0 = not yet, 1 = installed, -1 = failed.
static int gAudioCrashHandler;

void WiiUDiag_audioEnter(void) {
    if (__atomic_load_n(&gAudioCrashHandler, __ATOMIC_RELAXED) == 0) {
        __atomic_store_n(&gAudioCrashHandler, WHBInitCrashHandler() ? 1 : -1, __ATOMIC_RELEASE);
    }
    __atomic_add_fetch(&gDiagAudioEntered, 1, __ATOMIC_RELAXED);
}

void WiiUDiag_audioFinish(void) {
    WiiUDiag_audioStage("idle");
    __atomic_add_fetch(&gDiagAudioFinished, 1, __ATOMIC_RELAXED);
}

// Saves the freeze report and the buffered log to freeze.txt. This runs on its
// own thread so that a hung SD card cannot stop the watchdog showing its screen.
static char gFreezePath[512];
static OSThread gReportThread;
static uint8_t gReportStack[32 * 1024] __attribute__((aligned(16)));
static uint32_t gReportDone;

static int freezeReportMain(int argc, void* argv) {
    (void) argc;
    const char* report = (const char*) argv;
    int fd = open(gFreezePath, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        write(fd, report, strlen(report));
        fsync(fd);  // the report is safe before the longer log is written
        uint32_t count = __atomic_load_n(&gLogRingCount, __ATOMIC_ACQUIRE);
        uint32_t first = count > LOG_RING_LINES ? count - LOG_RING_LINES : 0;
        for (uint32_t i = first; i < count; ++i) {
            const char* slot = gLogRing[i % LOG_RING_LINES];
            write(fd, slot, logLineLength(slot));
            write(fd, "\n", 1);
        }
        fsync(fd);
        close(fd);
    }
    __atomic_store_n(&gReportDone, 1, __ATOMIC_RELEASE);
    return 0;
}

static int diagWorkerMain(int argc, void* argv) {
    (void) argc;
    (void) argv;
    uint32_t previous = __atomic_load_n(&gDiagFrame, __ATOMIC_ACQUIRE);
    unsigned stalled = 0;
    uint32_t vmAtStall = 0, audioAtStall = 0;
    while (!__atomic_load_n(&gDiagStop, __ATOMIC_ACQUIRE)) {
        OSSleepTicks(OSMicrosecondsToTicks(250000));
        if (__atomic_load_n(&gDiagStop, __ATOMIC_ACQUIRE)) break;
        uint32_t frame = __atomic_load_n(&gDiagFrame, __ATOMIC_ACQUIRE);
        if (frame != previous) {
            stalled = 0;
            previous = frame;
            continue;
        }
        // Do not touch the SD card here: if it (or the log file) is what hung,
        // a write from this thread would block too and report nothing.
        // Waiting in the background (HOME menu) is not a freeze.
        if (!ProcUIInForeground()) {
            stalled = 0;
            continue;
        }
        if (++stalled == 4) {  // baseline one second into the stall
            vmAtStall = gVMDiagProgress;
            audioAtStall = __atomic_load_n(&gDiagAudioEntered, __ATOMIC_RELAXED);
        }
        if (stalled != 40) continue;  // 40 x 250 ms = 10 s
        const char* stage = __atomic_load_n(&gDiagStage, __ATOMIC_ACQUIRE);
        int room = __atomic_load_n(&gDiagRoom, __ATOMIC_RELAXED);
        unsigned started = __atomic_load_n(&gDiagAudioEntered, __ATOMIC_RELAXED);
        unsigned finished = __atomic_load_n(&gDiagAudioFinished, __ATOMIC_RELAXED);
        if (__atomic_load_n(&gDiagFrame, __ATOMIC_ACQUIRE) != frame) continue;
        const char* audioStage = __atomic_load_n(&gDiagAudioStage, __ATOMIC_ACQUIRE);
        int32_t lastEvent = __atomic_load_n(&gDiagLastEvent, __ATOMIC_ACQUIRE);
        uint32_t lastInstance = __atomic_load_n(&gDiagLastInstance, __ATOMIC_RELAXED);
        const char* builtin = gVMDiagBuiltin;
        uint32_t stack[8];
        diagStackTrace(gDiagMainThread, stack);
        static char line[1280];  // OSFatal needs it to stay valid
        int used = snprintf(line, sizeof(line),
            "CINNAMON FROZE - photograph this, then hold POWER.\n"
            "frame=%u room=%d\nstage=%s\n"
            "event=%d depth=%u inst=%u\n"
            "builtin=%s\n"
            "vm_moved=%u loop_at=0x%x\n"
            "audio=%u/%u moved=%u %s\n"
            "save start=%u end=%u  file start=%u end=%u\n"
            "file_op=%s %s %s\n"
            "gpu=%u/%u fail=%u alloc_fail=%u log=%u/%u\n"
            "main_state=%u  decode snd=%d at %u/%u\n"
            "stack %08x %08x %08x %08x\n"
            "      %08x %08x %08x %08x\n",
            (unsigned) frame, room, stage,
            (int) lastEvent, (unsigned) gVMDiagDepth, (unsigned) lastInstance,
            builtin != NULL ? builtin : "none",
            (unsigned) (gVMDiagProgress - vmAtStall), (unsigned) gVMDiagOffset,
            started, finished, (unsigned) (started - audioAtStall), audioStage,
            (unsigned) __atomic_load_n(&gDiagSaveStarted, __ATOMIC_ACQUIRE),
            (unsigned) __atomic_load_n(&gDiagSaveEnded, __ATOMIC_ACQUIRE),
            (unsigned) __atomic_load_n(&gDiagFsStarted, __ATOMIC_ACQUIRE),
            (unsigned) __atomic_load_n(&gDiagFsEnded, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gDiagFsOp, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gDiagFsStepName, __ATOMIC_ACQUIRE), gDiagFsPath,
            (unsigned) __atomic_load_n(&gDiagGpuWaitStarted, __ATOMIC_RELAXED),
            (unsigned) __atomic_load_n(&gDiagGpuWaitEnded, __ATOMIC_RELAXED),
            (unsigned) __atomic_load_n(&gDiagGpuWaitFailed, __ATOMIC_RELAXED),
            (unsigned) __atomic_load_n(&gDiagAllocFailures, __ATOMIC_ACQUIRE),
            (unsigned) __atomic_load_n(&gDiagLogStarted, __ATOMIC_RELAXED),
            (unsigned) __atomic_load_n(&gDiagLogFinished, __ATOMIC_RELAXED),
            gDiagMainThread != NULL ? (unsigned) gDiagMainThread->state : 0u,
            (int) __atomic_load_n(&gDiagDecodeSound, __ATOMIC_RELAXED),
            (unsigned) __atomic_load_n(&gDiagDecodeOffset, __ATOMIC_RELAXED),
            (unsigned) __atomic_load_n(&gDiagDecodeSize, __ATOMIC_RELAXED),
            (unsigned) stack[0], (unsigned) stack[1], (unsigned) stack[2], (unsigned) stack[3],
            (unsigned) stack[4], (unsigned) stack[5], (unsigned) stack[6], (unsigned) stack[7]);
        // Newest buffered lines about input, state and sound (skips profiling).
        uint32_t count = __atomic_load_n(&gLogRingCount, __ATOMIC_ACQUIRE);
        uint32_t picked[2];
        int found = 0;
        for (uint32_t back = 1; back <= count && back <= LOG_RING_LINES && found < 2; ++back) {
            const char* text = gLogRing[(count - back) % LOG_RING_LINES];
            if (strncmp(text, "wiiu_key", 8) == 0 || strncmp(text, "wiiu_state", 10) == 0 ||
                    strncmp(text, "wiiu_sound", 10) == 0)
                picked[found++] = (count - back) % LOG_RING_LINES;
        }
        while (found > 0 && used >= 0 && (size_t) used < sizeof(line)) {
            used += snprintf(line + used, sizeof(line) - (size_t) used,
                "> %.60s\n", gLogRing[picked[--found]]);
        }
        if (gFreezePath[0] != '\0' && OSCreateThread(&gReportThread, freezeReportMain, 0,
                line, gReportStack + sizeof(gReportStack), sizeof(gReportStack), 8,
                OS_THREAD_ATTRIB_AFFINITY_ANY)) {
            OSResumeThread(&gReportThread);
            for (int i = 0; i < 32 && !__atomic_load_n(&gReportDone, __ATOMIC_ACQUIRE); ++i)
                OSSleepTicks(OSMicrosecondsToTicks(250000));  // at most 8 s
        }
        OSFatal(line);
    }
    return 0;
}

typedef struct {
    OSMutex mutex;
    float progress;
    int32_t lastChunkIndex;
    char* dataWinPath;
    DataWin* dataWin;
    VMContext* vm;
    WiiUFileSystem* fileSystem;
    Runner* runner;
    bool completed;
    bool failed;
} WiiULoadingState;

typedef struct {
    bool keyHeld[GML_KEY_COUNT];
} WiiUInputState;

typedef struct {
    uint32_t vpadButton;
    int32_t gmlKey;
} WiiUKeyMap;

typedef struct {
    uint32_t wpadButton;
    int32_t gmlKey;
} WiiUWiimoteKeyMap;

static void dataWinProgressCallback(
    const char* chunkName,
    int chunkIndex,
    int totalChunks,
    DataWin* dataWin,
    void* userData
);

static const WiiUKeyMap WIIU_KEY_MAPS[] = {
    { VPAD_BUTTON_UP, VK_UP },
    { VPAD_BUTTON_DOWN, VK_DOWN },
    { VPAD_BUTTON_LEFT, VK_LEFT },
    { VPAD_BUTTON_RIGHT, VK_RIGHT },
    { VPAD_BUTTON_A, 'Z' },
    { VPAD_BUTTON_B, 'X' },
    { VPAD_BUTTON_X, 'C' },
    { VPAD_BUTTON_Y, 'C' },
    { VPAD_BUTTON_PLUS, VK_ENTER },
    { VPAD_BUTTON_MINUS, VK_BACKSPACE },
    { VPAD_BUTTON_L, VK_PAGEDOWN },
    { VPAD_BUTTON_R, VK_PAGEUP },
    { VPAD_BUTTON_ZL, VK_SHIFT },
};

static const WiiUWiimoteKeyMap WIIU_WIIMOTE_HORIZONTAL_KEY_MAPS[] = {
    { WPAD_BUTTON_LEFT, VK_DOWN },
    { WPAD_BUTTON_RIGHT, VK_UP },
    { WPAD_BUTTON_UP, VK_LEFT },
    { WPAD_BUTTON_DOWN, VK_RIGHT },
    { WPAD_BUTTON_PLUS, 'C' },
    { WPAD_BUTTON_MINUS, 'C' },
    { WPAD_BUTTON_2, 'Z' },
    { WPAD_BUTTON_1, 'X' },
};

static const WiiUWiimoteKeyMap WIIU_PRO_CONTROLLER_KEY_MAPS[] = {
    { WPAD_PRO_BUTTON_UP, VK_UP },
    { WPAD_PRO_BUTTON_DOWN, VK_DOWN },
    { WPAD_PRO_BUTTON_LEFT, VK_LEFT },
    { WPAD_PRO_BUTTON_RIGHT, VK_RIGHT },
    { WPAD_PRO_BUTTON_A, 'Z' },
    { WPAD_PRO_BUTTON_B, 'X' },
    { WPAD_PRO_BUTTON_X, 'C' },
    { WPAD_PRO_BUTTON_Y, 'C' },
    { WPAD_PRO_BUTTON_PLUS, VK_ENTER },
    { WPAD_PRO_BUTTON_MINUS, VK_BACKSPACE },
    { WPAD_PRO_BUTTON_L, VK_PAGEDOWN },
    { WPAD_PRO_BUTTON_R, VK_PAGEUP },
    { WPAD_PRO_BUTTON_ZL, VK_SHIFT },
};

static const WiiUWiimoteKeyMap WIIU_CLASSIC_CONTROLLER_KEY_MAPS[] = {
    { WPAD_CLASSIC_BUTTON_UP, VK_UP },
    { WPAD_CLASSIC_BUTTON_DOWN, VK_DOWN },
    { WPAD_CLASSIC_BUTTON_LEFT, VK_LEFT },
    { WPAD_CLASSIC_BUTTON_RIGHT, VK_RIGHT },
    { WPAD_CLASSIC_BUTTON_A, 'Z' },
    { WPAD_CLASSIC_BUTTON_B, 'X' },
    { WPAD_CLASSIC_BUTTON_X, 'C' },
    { WPAD_CLASSIC_BUTTON_Y, 'C' },
    { WPAD_CLASSIC_BUTTON_PLUS, VK_ENTER },
    { WPAD_CLASSIC_BUTTON_MINUS, VK_BACKSPACE },
    { WPAD_CLASSIC_BUTTON_L, VK_PAGEDOWN },
    { WPAD_CLASSIC_BUTTON_R, VK_PAGEUP },
    { WPAD_CLASSIC_BUTTON_ZL, VK_SHIFT },
};

// Receives the report from WUT's crash handler and puts it in the boot log.
static void crashLogHandler(const char* message) {
    if (gBootLogFd < 0 || message == NULL) return;
    write(gBootLogFd, message, strlen(message));
    write(gBootLogFd, "\n", 1);
    fsync(gBootLogFd);
    logRingFlush();  // after the report, so that is on the card first
}

static void bootLog(const char* message) {
    if (gBootLogFd < 0 || message == NULL) return;

    if (strncmp(message, "vm:", 3) == 0) return;
    if (strncmp(message, "perf:", 5) == 0) return;
    if (strncmp(message, "wiiu_audio: playSound begin", 27) == 0) return;
    if (strncmp(message, "wiiu_audio: playSound end", 25) == 0) return;
    if (strncmp(message, "wiiu_audio: decodeSound begin", 29) == 0) return;
    if (strncmp(message, "wiiu_audio: audo entry", 22) == 0) return;
    if (strncmp(message, "wiiu_audio: audo head", 21) == 0) return;
    if (strncmp(message, "wiiu_audio: try path=", 21) == 0) return;
    if (strncmp(message, "wiiu_audio: external decode ok", 30) == 0) return;

    if (__atomic_load_n(&gLogBuffered, __ATOMIC_ACQUIRE)) {
        logRingAdd(message);
        return;
    }

    __atomic_add_fetch(&gDiagLogStarted, 1, __ATOMIC_RELAXED);
    write(gBootLogFd, message, strlen(message));
    write(gBootLogFd, "\n", 1);

    if (
        strncmp(message, "stage:", 6) == 0 ||
        strncmp(message, "frame:", 6) == 0 ||
        strncmp(message, "runner:", 7) == 0 ||
        strncmp(message, "shutdown:", 9) == 0 ||
        strncmp(message, "datawin:", 8) == 0 ||
        strncmp(message, "procui:", 7) == 0 ||
        strncmp(message, "wiiu_", 5) == 0 ||
        strncmp(message, "perf:", 5) == 0
    ) {
        fsync(gBootLogFd);
    }
    __atomic_add_fetch(&gDiagLogFinished, 1, __ATOMIC_RELAXED);
}

void VM_platformSoundTrace(const char* message) {
    bootLog(message);
}

// Query only expanded heaps that provide their own synchronization. A missing
// or unsupported heap is reported as -1, never as zero free bytes.
typedef struct {
    int64_t freeBytes, largestBytes;
} WiiUHeapSnapshot;

static WiiUHeapSnapshot diagHeapSnapshot(MEMHeapHandle heap) {
    WiiUHeapSnapshot result = {-1, -1};
    if (heap != NULL && heap->tag == MEM_EXPANDED_HEAP_TAG &&
            (heap->flags & MEM_HEAP_FLAG_USE_LOCK) != 0) {
        result.freeBytes = MEMGetTotalFreeSizeForExpHeap(heap);
        result.largestBytes = MEMGetAllocatableSizeForExpHeapEx(heap, 32);
    }
    return result;
}

extern void Instance_diagCounts(uint32_t* created, uint32_t* freed);

// Sample completed frames, not the audio callback or watchdog. The reported
// graphics bytes describe owned surfaces and buffer capacities, not all GX2
// allocations; the present texture aliases the scene color buffer.
static void diagMemorySnapshot(Runner* runner, WiiURenderer* renderer, uint32_t frame) {
    WiiUDiag_stage("memory snapshot: heaps");
    MEMHeapHandle cpuHeap = MEMFindContainHeap(runner);
    MEMHeapHandle gpuHeap = renderer->sceneTarget.colorBuffer.surface.image != NULL
        ? MEMFindContainHeap(renderer->sceneTarget.colorBuffer.surface.image) : NULL;
    // A small real allocation verifies that the containing-heap reading is
    // meaningful. The containing heap can be a parent of the real allocator.
    WiiUDiag_stage("memory snapshot: allocation probe");
    void* probe = malloc(4096);
    bool probeOK = probe != NULL;
    MEMHeapHandle probeHeap = probeOK ? MEMFindContainHeap(probe) : NULL;
    if (probeOK) free(probe);
    else WiiUDiag_allocFailure("heap probe", 4096);
    WiiUDiag_stage("memory snapshot: heap cross-check");
    MEMHeapHandle mem2Heap = MEMGetBaseHeapHandle(MEM_BASE_HEAP_MEM2);
    WiiUHeapSnapshot cpu = diagHeapSnapshot(cpuHeap);
    bool sameHeap = cpuHeap != NULL && cpuHeap == gpuHeap;
    WiiUHeapSnapshot gpu = sameHeap ? cpu : diagHeapSnapshot(gpuHeap);
    WiiUHeapSnapshot mem2 = mem2Heap != NULL && mem2Heap == cpuHeap ? cpu :
        mem2Heap != NULL && mem2Heap == gpuHeap ? gpu : diagHeapSnapshot(mem2Heap);
    WiiUHeapSnapshot probeStats = probeHeap != NULL && probeHeap == cpuHeap ? cpu :
        probeHeap != NULL && probeHeap == gpuHeap ? gpu :
        probeHeap != NULL && probeHeap == mem2Heap ? mem2 : diagHeapSnapshot(probeHeap);
    // A completed allocation/free with a zero-free reading is contradictory
    // evidence, not proof of exhaustion; keep the raw readings for comparison.
    bool suspectReading = probeOK && probeStats.freeBytes == 0;

    WiiUDiag_stage("memory snapshot: objects");
    uint64_t textureBytes = 0;
    uint32_t textureCount = 0;
    for (uint32_t i = 0; i < renderer->texturePageCount; ++i) {
        WiiUTexturePage* page = &renderer->texturePages[i];
        if (page->texture.surface.image != NULL) {
            textureBytes += page->texture.surface.imageSize;
            ++textureCount;
        }
    }
    if (renderer->whiteTexture.texture.surface.image != NULL) {
        textureBytes += renderer->whiteTexture.texture.surface.imageSize;
        ++textureCount;
    }
    uint64_t sceneBytes = renderer->sceneTarget.colorBuffer.surface.image != NULL
        ? renderer->sceneTarget.colorBuffer.surface.imageSize : 0;
    uint64_t vertexBytes = (uint64_t) renderer->batchVertexCapacity * sizeof(WiiUBatchVertex);
    uint64_t commandBytes = (uint64_t) renderer->commandCapacity * sizeof(WiiUQuadCommand);

    uint32_t created, freed;
    Instance_diagCounts(&created, &freed);
    uint64_t savedInstances = 0, instanceVars = 0, instanceArrayEntries = 0;
    if (runner->savedRoomStates != NULL) {
        for (uint32_t i = 0; i < runner->dataWin->room.count; ++i)
            savedInstances += (uint64_t) arrlen(runner->savedRoomStates[i].instances);
    }
    for (ptrdiff_t i = 0; i < arrlen(runner->instances); ++i) {
        Instance* inst = runner->instances[i];
        if (inst == NULL) continue;
        instanceVars += (uint64_t) hmlen(inst->selfVars);
        instanceArrayEntries += (uint64_t) hmlen(inst->selfArrayMap);
    }
    char line[1280];
    snprintf(line, sizeof(line),
        "wiiu_mem12: frame=%u room=%d cpu_free=%lld cpu_largest32=%lld gpu_free=%lld gpu_largest32=%lld shared_heap=%u textures=%u texture_bytes=%llu scene_bytes=%llu vertex_bytes=%llu command_bytes=%llu inst_created=%u inst_freed=%u inst_live=%u room_instances=%u saved_instances=%llu self_vars=%llu self_arrays=%llu global_arrays=%u vm_stack=%d probe_ok=%u probe_matches_cpu=%u probe_free=%lld probe_largest32=%lld heap_read_suspect=%u mem2_free=%lld mem2_largest32=%lld mem2_matches_cpu=%u gpu_wait_start=%u gpu_wait_end=%u gpu_wait_fail=%u alloc_fail=%u last_alloc_kind=%s last_alloc_bytes=%u",
        (unsigned) frame, runner->currentRoomIndex, (long long) cpu.freeBytes,
        (long long) cpu.largestBytes, (long long) gpu.freeBytes, (long long) gpu.largestBytes,
        (unsigned) sameHeap, (unsigned) textureCount, (unsigned long long) textureBytes,
        (unsigned long long) sceneBytes, (unsigned long long) vertexBytes,
        (unsigned long long) commandBytes, (unsigned) created, (unsigned) freed,
        (unsigned) (created - freed), (unsigned) arrlen(runner->instances),
        (unsigned long long) savedInstances, (unsigned long long) instanceVars,
        (unsigned long long) instanceArrayEntries, (unsigned) hmlen(runner->vmContext->globalArrayMap),
        runner->vmContext->stack.top, (unsigned) probeOK,
        (unsigned) (probeHeap != NULL && probeHeap == cpuHeap),
        (long long) probeStats.freeBytes, (long long) probeStats.largestBytes,
        (unsigned) suspectReading, (long long) mem2.freeBytes, (long long) mem2.largestBytes,
        (unsigned) (mem2Heap != NULL && mem2Heap == cpuHeap),
        (unsigned) __atomic_load_n(&gDiagGpuWaitStarted, __ATOMIC_RELAXED),
        (unsigned) __atomic_load_n(&gDiagGpuWaitEnded, __ATOMIC_RELAXED),
        (unsigned) __atomic_load_n(&gDiagGpuWaitFailed, __ATOMIC_RELAXED),
        (unsigned) __atomic_load_n(&gDiagAllocFailures, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDiagAllocFailureKind, __ATOMIC_RELAXED),
        (unsigned) __atomic_load_n(&gDiagAllocFailureBytes, __ATOMIC_RELAXED));
    WiiUDiag_stage("memory snapshot: log");
    bootLog(line);
    __atomic_store_n(&gDiagLastMemoryFrame, frame, __ATOMIC_RELEASE);
}

static void openBootLog(void) {
    if (!WHBMountSdCard()) return;

    const char* mountPath = WHBGetSdCardMountPath();
    if (mountPath == NULL) return;

    char logPath[512];
    snprintf(logPath, sizeof(logPath), "%s/wiiu/apps/cinnamon/bootlog.txt", mountPath);
    snprintf(gFreezePath, sizeof(gFreezePath), "%s/wiiu/apps/cinnamon/freeze.txt", mountPath);
    remove(gFreezePath);  // so an old report is never mistaken for a new one
    gBootLogFd = open(logPath, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (gBootLogFd < 0) return;

    bootLog("stage: sd mounted");
}

static char* duplicateDirname(const char* path) {
    const char* lastSlash = strrchr(path, '/');
    if (lastSlash == NULL) return strdup(".");
    size_t length = (size_t) (lastSlash - path);
    char* dir = malloc(length + 1);
    memcpy(dir, path, length);
    dir[length] = '\0';
    return dir;
}

static bool fileExistsAtPath(const char* path) {
    if (path == NULL) return false;
    struct stat st;
    return stat(path, &st) == 0;
}

static char* buildDefaultDataWinPath(const char* argv0) {
    const char* mountPath = WHBGetSdCardMountPath();
    if (mountPath != NULL) {
        char sdAppPath[512];
        snprintf(sdAppPath, sizeof(sdAppPath), "%s/wiiu/apps/cinnamon/data.win", mountPath);
        if (fileExistsAtPath(sdAppPath)) return strdup(sdAppPath);
    }

    if (fileExistsAtPath("/vol/content/data.win")) {
        return strdup("/vol/content/data.win");
    }

    char* dir = duplicateDirname(argv0);
    size_t dirLen = strlen(dir);
    const char suffix[] = "/data.win";
    char* result = malloc(dirLen + sizeof(suffix));
    memcpy(result, dir, dirLen);
    memcpy(result + dirLen, suffix, sizeof(suffix));
    free(dir);
    return result;
}

static int32_t clampRenderDimension(int32_t value, int32_t fallback, int32_t maxValue) {
    if (value <= 0) value = fallback;
    if (value > maxValue) value = maxValue;
    return value;
}

static double elapsedMs(OSTime start, OSTime end) {
    return (double) OSTicksToMicroseconds(end - start) / 1000.0;
}

// Main-thread-only timing windows. All values are wall-clock milliseconds.
enum {
    TIMING_INPUT, TIMING_VM, TIMING_AUDIO, TIMING_BEGIN,
    TIMING_DRAW, TIMING_PRESENT, TIMING_OTHER, TIMING_WORK,
    TIMING_WAIT, TIMING_TOTAL, TIMING_GAP, TIMING_COUNT
};

typedef struct {
    int32_t fromRoom, toRoom;
    double target;
    unsigned frames, overBudget, slow;
    double sum[TIMING_COUNT], peak[TIMING_COUNT];
} WiiUFrameTiming;

static void flushFrameTiming(WiiUFrameTiming* t) {
    if (!t->frames) return;
    static const char* const names[TIMING_COUNT] = {
        "input", "vm", "audio", "begin", "draw", "present", "other",
        "work", "wait", "total", "gap"
    };
    char line[768];
    int n = snprintf(line, sizeof(line),
        "wiiu_timing: room=%d->%d n=%u target=%.2f over_work=%u slow_total=%u avg/peak_ms",
        (int) t->fromRoom, (int) t->toRoom, t->frames, t->target,
        t->overBudget, t->slow);
    if (n > 0 && (size_t) n < sizeof(line)) {
        size_t used = (size_t) n;
        for (unsigned i = 0; i < TIMING_COUNT; ++i) {
            n = snprintf(line + used, sizeof(line) - used, " %s=%.2f/%.2f",
                names[i], t->sum[i] / t->frames, t->peak[i]);
            if (n < 0 || (size_t) n >= sizeof(line) - used) break;
            used += (size_t) n;
        }
        WiiUDiag_stage("timing log");
        bootLog(line);
    }
    memset(t, 0, sizeof(*t));
}

static void recordFrameTiming(WiiUFrameTiming* t, int32_t fromRoom,
        int32_t toRoom, double target, const double* ms) {
    if (t->frames && (t->fromRoom != fromRoom || t->toRoom != toRoom ||
            t->target != target)) {
        flushFrameTiming(t);
    }
    t->fromRoom = fromRoom;
    t->toRoom = toRoom;
    t->target = target;
    ++t->frames;
    if (ms[TIMING_WORK] > target) ++t->overBudget;
    // Allow a little scheduler/sleep jitter before calling a frame slow.
    if (ms[TIMING_TOTAL] > target + 2.0) ++t->slow;
    for (unsigned i = 0; i < TIMING_COUNT; ++i) {
        t->sum[i] += ms[i];
        if (ms[i] > t->peak[i]) t->peak[i] = ms[i];
    }
    if (t->frames >= 120 || fromRoom != toRoom) flushFrameTiming(t);
}

static void clearAllInputState(WiiUInputState* inputState, RunnerKeyboardState* keyboard) {
    if (inputState != NULL) {
        memset(inputState->keyHeld, 0, sizeof(inputState->keyHeld));
    }
    if (keyboard == NULL) return;

    repeat(GML_KEY_COUNT, i) {
        if (keyboard->keyDown[i]) {
            RunnerKeyboard_onKeyUp(keyboard, i);
        }
    }
    RunnerKeyboard_beginFrame(keyboard);
}

static bool waitForForegroundRestore(void) {
    bool loggedWait = false;
    while (WHBProcIsRunning()) {
        if (!loggedWait) {
            bootLog("procui: waiting for foreground");
            loggedWait = true;
        }

        ProcUIStatus status = ProcUIProcessMessages(TRUE);
        switch (status) {
            case PROCUI_STATUS_IN_FOREGROUND:
                bootLog("procui: foreground restored");
                return true;
            case PROCUI_STATUS_RELEASE_FOREGROUND:
                bootLog("procui: release foreground");
                ProcUIDrawDoneRelease();
                break;
            case PROCUI_STATUS_IN_BACKGROUND:
                OSSleepTicks(OSMicrosecondsToTicks(50000));
                break;
            case PROCUI_STATUS_EXITING:
                bootLog("procui: exiting while backgrounded");
                WHBProcStopRunning();
                return false;
        }
    }

    if (loggedWait) bootLog("procui: stopped while backgrounded");
    return WHBProcIsRunning();
}

static void pumpProcUIState(void) {
    if (!ProcUIIsRunning()) return;
    ProcUIProcessMessages(FALSE);
}

static void setLoadingProgress(WiiULoadingState* state, float progress) {
    if (state == NULL) return;
    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;

    OSLockMutex(&state->mutex);
    state->progress = progress;
    OSUnlockMutex(&state->mutex);
}

static float getLoadingProgress(WiiULoadingState* state) {
    float progress = 0.0f;
    if (state == NULL) return progress;

    OSLockMutex(&state->mutex);
    progress = state->progress;
    OSUnlockMutex(&state->mutex);
    return progress;
}

static int loadingWorkerThreadMain(int argc, void* argv) {
    (void) argc;
    WiiULoadingState* state = (WiiULoadingState*) argv;
    if (state == NULL) return 1;

    bootLog("stage: worker before DataWin_parse");
    DataWin* dataWin = DataWin_parse(
        state->dataWinPath,
        (DataWinParserOptions) {
            .parseGen8 = true,
            .parseOptn = true,
            .parseLang = true,
            .parseExtn = true,
            .parseSond = true,
            .parseAgrp = true,
            .parseSprt = true,
            .parseBgnd = true,
            .parsePath = true,
            .parseScpt = true,
            .parseGlob = true,
            .parseShdr = true,
            .parseFont = true,
            .parseTmln = true,
            .parseObjt = true,
            .parseRoom = true,
            .parseTpag = true,
            .parseCode = true,
            .parseVari = true,
            .parseFunc = true,
            .parseStrg = true,
            .parseTxtr = true,
            .parseAudo = true,
            .skipLoadingPreciseMasksForNonPreciseSprites = true,
            .progressCallback = dataWinProgressCallback,
            .progressCallbackUserData = state,
        }
    );
    bootLog("stage: worker after DataWin_parse");
    if (dataWin == NULL) {
        OSLockMutex(&state->mutex);
        state->failed = true;
        state->completed = true;
        OSUnlockMutex(&state->mutex);
        return 1;
    }
    setLoadingProgress(state, 0.78f);

    bootLog("stage: worker before VM_create");
    VMContext* vm = VM_create(dataWin);
    bootLog("stage: worker after VM_create");
    setLoadingProgress(state, 0.82f);

    WiiUFileSystem* fileSystem = WiiUFileSystem_create(state->dataWinPath);
    bootLog("stage: worker after WiiUFileSystem_create");
    setLoadingProgress(state, 0.86f);

    Runner* runner = Runner_create(dataWin, vm, (FileSystem*) fileSystem);
    bootLog("stage: worker after Runner_create");
    setLoadingProgress(state, 0.90f);

    OSLockMutex(&state->mutex);
    state->dataWin = dataWin;
    state->vm = vm;
    state->fileSystem = fileSystem;
    state->runner = runner;
    state->completed = true;
    OSUnlockMutex(&state->mutex);
    return 0;
}

static int32_t resolveMappedKey(const RunnerKeyboardState* keyboard, int32_t gmlKey) {
    int32_t mappedKey = gmlKey;
    if (gmlKey >= 0 && gmlKey < GML_KEY_COUNT) {
        mappedKey = keyboard->keyMap[gmlKey];
    }
    return mappedKey;
}

static void setDesiredKeyState(bool* desiredKeys, const RunnerKeyboardState* keyboard, int32_t gmlKey, bool isHeld) {
    int32_t mappedKey = resolveMappedKey(keyboard, gmlKey);
    if (mappedKey >= 0 && mappedKey < GML_KEY_COUNT && isHeld) {
        desiredKeys[mappedKey] = true;
    }
}

static void syncKeyState(WiiUInputState* inputState, RunnerKeyboardState* keyboard, int32_t gmlKey, bool isHeld) {
    int32_t mappedKey = resolveMappedKey(keyboard, gmlKey);
    bool wasHeld = (mappedKey >= 0 && mappedKey < GML_KEY_COUNT)
        ? inputState->keyHeld[mappedKey]
        : false;
    if (isHeld && !wasHeld) {
        RunnerKeyboard_onKeyDown(keyboard, gmlKey);
    } else if (!isHeld && wasHeld) {
        RunnerKeyboard_onKeyUp(keyboard, gmlKey);
    }
    if (mappedKey >= 0 && mappedKey < GML_KEY_COUNT) {
        inputState->keyHeld[mappedKey] = isHeld;
    }
}

static void accumulateButtonsToDesiredKeys(bool* desiredKeys, RunnerKeyboardState* keyboard, uint32_t held) {
    repeat(sizeof(WIIU_KEY_MAPS) / sizeof(WIIU_KEY_MAPS[0]), i) {
        int32_t gmlKey = WIIU_KEY_MAPS[i].gmlKey;
        if (gmlKey == VK_LEFT || gmlKey == VK_RIGHT || gmlKey == VK_UP || gmlKey == VK_DOWN) {
            continue;
        }
        setDesiredKeyState(desiredKeys, keyboard, gmlKey, (held & WIIU_KEY_MAPS[i].vpadButton) != 0);
    }
}

static void accumulateWiimoteButtonsToDesiredKeys(bool* desiredKeys, RunnerKeyboardState* keyboard, uint32_t held) {
    repeat(sizeof(WIIU_WIIMOTE_HORIZONTAL_KEY_MAPS) / sizeof(WIIU_WIIMOTE_HORIZONTAL_KEY_MAPS[0]), i) {
        setDesiredKeyState(
            desiredKeys,
            keyboard,
            WIIU_WIIMOTE_HORIZONTAL_KEY_MAPS[i].gmlKey,
            (held & WIIU_WIIMOTE_HORIZONTAL_KEY_MAPS[i].wpadButton) != 0
        );
    }
}

static void accumulateProButtonsToDesiredKeys(bool* desiredKeys, RunnerKeyboardState* keyboard, uint32_t held) {
    repeat(sizeof(WIIU_PRO_CONTROLLER_KEY_MAPS) / sizeof(WIIU_PRO_CONTROLLER_KEY_MAPS[0]), i) {
        setDesiredKeyState(
            desiredKeys,
            keyboard,
            WIIU_PRO_CONTROLLER_KEY_MAPS[i].gmlKey,
            (held & WIIU_PRO_CONTROLLER_KEY_MAPS[i].wpadButton) != 0
        );
    }
}

static void accumulateClassicButtonsToDesiredKeys(bool* desiredKeys, RunnerKeyboardState* keyboard, uint32_t held) {
    repeat(sizeof(WIIU_CLASSIC_CONTROLLER_KEY_MAPS) / sizeof(WIIU_CLASSIC_CONTROLLER_KEY_MAPS[0]), i) {
        setDesiredKeyState(
            desiredKeys,
            keyboard,
            WIIU_CLASSIC_CONTROLLER_KEY_MAPS[i].gmlKey,
            (held & WIIU_CLASSIC_CONTROLLER_KEY_MAPS[i].wpadButton) != 0
        );
    }
}

static bool axisPressedNegative(float value, bool wasHeld) {
    const float pressDeadzone = 0.40f;
    const float releaseDeadzone = 0.24f;
    return value <= -(wasHeld ? releaseDeadzone : pressDeadzone);
}

static bool axisPressedPositive(float value, bool wasHeld) {
    const float pressDeadzone = 0.40f;
    const float releaseDeadzone = 0.24f;
    return value >= (wasHeld ? releaseDeadzone : pressDeadzone);
}

static void accumulateDirectionalInputToDesiredKeys(bool* desiredKeys, WiiUInputState* inputState, RunnerKeyboardState* keyboard, uint32_t held, const VPADStatus* status) {
    bool leftWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_LEFT)];
    bool rightWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_RIGHT)];
    bool upWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_UP)];
    bool downWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_DOWN)];

    bool leftHeld = (held & VPAD_BUTTON_LEFT) != 0 ||
        axisPressedNegative(status->leftStick.x, leftWasHeld);
    bool rightHeld = (held & VPAD_BUTTON_RIGHT) != 0 ||
        axisPressedPositive(status->leftStick.x, rightWasHeld);
    bool upHeld = (held & VPAD_BUTTON_UP) != 0 ||
        axisPressedPositive(status->leftStick.y, upWasHeld);
    bool downHeld = (held & VPAD_BUTTON_DOWN) != 0 ||
        axisPressedNegative(status->leftStick.y, downWasHeld);

    setDesiredKeyState(desiredKeys, keyboard, VK_LEFT, leftHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_RIGHT, rightHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_UP, upHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_DOWN, downHeld);
}

static void accumulateProDirectionalInputToDesiredKeys(
    bool* desiredKeys,
    WiiUInputState* inputState,
    RunnerKeyboardState* keyboard,
    uint32_t held,
    const KPADStatus* status
) {
    bool leftWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_LEFT)];
    bool rightWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_RIGHT)];
    bool upWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_UP)];
    bool downWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_DOWN)];

    bool leftHeld = (held & WPAD_PRO_BUTTON_LEFT) != 0 ||
        axisPressedNegative(status->pro.leftStick.x, leftWasHeld);
    bool rightHeld = (held & WPAD_PRO_BUTTON_RIGHT) != 0 ||
        axisPressedPositive(status->pro.leftStick.x, rightWasHeld);
    bool upHeld = (held & WPAD_PRO_BUTTON_UP) != 0 ||
        axisPressedPositive(status->pro.leftStick.y, upWasHeld);
    bool downHeld = (held & WPAD_PRO_BUTTON_DOWN) != 0 ||
        axisPressedNegative(status->pro.leftStick.y, downWasHeld);

    setDesiredKeyState(desiredKeys, keyboard, VK_LEFT, leftHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_RIGHT, rightHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_UP, upHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_DOWN, downHeld);
}

static void accumulateClassicDirectionalInputToDesiredKeys(
    bool* desiredKeys,
    WiiUInputState* inputState,
    RunnerKeyboardState* keyboard,
    uint32_t held,
    const KPADStatus* status
) {
    bool leftWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_LEFT)];
    bool rightWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_RIGHT)];
    bool upWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_UP)];
    bool downWasHeld = inputState->keyHeld[resolveMappedKey(keyboard, VK_DOWN)];

    bool leftHeld = (held & WPAD_CLASSIC_BUTTON_LEFT) != 0 ||
        axisPressedNegative(status->classic.leftStick.x, leftWasHeld);
    bool rightHeld = (held & WPAD_CLASSIC_BUTTON_RIGHT) != 0 ||
        axisPressedPositive(status->classic.leftStick.x, rightWasHeld);
    bool upHeld = (held & WPAD_CLASSIC_BUTTON_UP) != 0 ||
        axisPressedPositive(status->classic.leftStick.y, upWasHeld);
    bool downHeld = (held & WPAD_CLASSIC_BUTTON_DOWN) != 0 ||
        axisPressedNegative(status->classic.leftStick.y, downWasHeld);

    setDesiredKeyState(desiredKeys, keyboard, VK_LEFT, leftHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_RIGHT, rightHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_UP, upHeld);
    setDesiredKeyState(desiredKeys, keyboard, VK_DOWN, downHeld);
}

static void syncDesiredKeysToKeyboard(WiiUInputState* inputState, RunnerKeyboardState* keyboard, const bool* desiredKeys) {
    repeat(GML_KEY_COUNT, key) {
        bool isHeld = desiredKeys[key];
        bool wasHeld = inputState->keyHeld[key];
        if (isHeld && !wasHeld) {
            RunnerKeyboard_onKeyDown(keyboard, key);
        } else if (!isHeld && wasHeld) {
            RunnerKeyboard_onKeyUp(keyboard, key);
        }
        inputState->keyHeld[key] = isHeld;
    }
}

void Runner_platformBootLog(const char* message) { bootLog(message); }
void VM_platformBootLog(const char* message) { bootLog(message); }
void DataWin_platformBootLog(const char* message) { bootLog(message); }
void WiiUFileSystem_platformBootLog(const char* message) { bootLog(message); }
void WiiUAudio_platformBootLog(const char* message) { bootLog(message); }
void WiiURenderer_platformBootLog(const char* message) { bootLog(message); }

#include <stb/image/stb_image.h>

#define DOG_FRAME_W     21
#define DOG_FRAME_H     83
#define DOG_FRAME_COUNT  9
#define DOG_FRAME_STRIDE 21
#define DOG_FRAME_COPY_W 21
#define DOG_SCALE        12
#define DOG_REF_WIDTH    1920
#define DOG_REF_HEIGHT   1080
#define DOG_Y_OFFSET     -200

typedef struct {
    uint8_t* pixels; // RGBA8, row-major, DOG_FRAME_COPY_W * DOG_FRAME_H * 4 bytes per frame
    int      frameCount;
    bool     loaded;
} DogSprite;

static DogSprite gDogSprite = { NULL, 0, false };

static void dogSprite_load(void) {
    if (gDogSprite.loaded) return;
    const char path[] = "/vol/content/resources/wiiu/loadingDog.png";

    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        return;
    }
    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    rewind(f);
    uint8_t* fileData = (uint8_t*) malloc((size_t) fileSize);
    if (fileData == NULL) { fclose(f); return; }
    fread(fileData, 1, (size_t) fileSize, f);
    fclose(f);

    int w, h, channels;
    uint8_t* sheet = stbi_load_from_memory(fileData, (int) fileSize, &w, &h, &channels, 4);
    free(fileData);
    if (sheet == NULL) {
        bootLog("wiiu_loading: failed to decode loadingDog.png");
        return;
    }

    int sheetH = (h < DOG_FRAME_H) ? h : DOG_FRAME_H;
    int frameCount = w / DOG_FRAME_STRIDE;
    if (frameCount > DOG_FRAME_COUNT) frameCount = DOG_FRAME_COUNT;
    if (frameCount == 0) { stbi_image_free(sheet); return; }

    size_t frameBytes = (size_t)(DOG_FRAME_COPY_W * sheetH * 4);
    gDogSprite.pixels = (uint8_t*) malloc(frameBytes * (size_t) frameCount);
    if (gDogSprite.pixels == NULL) { stbi_image_free(sheet); return; }

    for (int fi = 0; fi < frameCount; fi++) {
        uint8_t* dst = gDogSprite.pixels + fi * frameBytes;
        for (int row = 0; row < sheetH; row++) {
            const uint8_t* src = sheet + (row * w + fi * DOG_FRAME_STRIDE) * 4;
            memcpy(dst + row * DOG_FRAME_COPY_W * 4, src, (size_t)(DOG_FRAME_COPY_W * 4));
        }
    }

    stbi_image_free(sheet);
    gDogSprite.frameCount = frameCount;
    gDogSprite.loaded = true;
    bootLog("wiiu_loading: loadingDog.png loaded");
}

static void dogSprite_free(void) {
    if (gDogSprite.pixels) { free(gDogSprite.pixels); gDogSprite.pixels = NULL; }
    gDogSprite.loaded = false;
}

static int resolveDogScale(uint32_t bufW, uint32_t bufH) {
    float modifier = 1.0f;

    if (bufW < DOG_REF_WIDTH || bufH < DOG_REF_HEIGHT) {
        float widthModifier = (float) bufW / (float) DOG_REF_WIDTH;
        float heightModifier = (float) bufH / (float) DOG_REF_HEIGHT;
        modifier = fminf(widthModifier, heightModifier);
    }

    int scale = (int) lroundf((float) DOG_SCALE * modifier);
    if (scale < 1) scale = 1;
    if (scale > DOG_SCALE) scale = DOG_SCALE;
    return scale;
}

static void blitDogFrame(uint32_t* pixels, uint32_t pitch,
                         uint32_t bufW, uint32_t bufH,
                         float progress) {
    if (!gDogSprite.loaded || gDogSprite.frameCount == 0) return;

    OSTime now = OSGetTime();
    OSTime startTime = gLoadingAnimationStartTime != 0 ? gLoadingAnimationStartTime : now;
    uint64_t elapsedUs = OSTicksToMicroseconds(now - startTime);
    uint64_t frameTicks = elapsedUs / 200000ull;
    int frameIndex = (int) (frameTicks % (uint64_t) gDogSprite.frameCount);

    int spriteW = DOG_FRAME_COPY_W;
    int spriteH = DOG_FRAME_H;

    int scale = resolveDogScale(bufW, bufH);
    int scaledW = spriteW * scale;
    int scaledH = spriteH * scale;

    int dogX = (int)((int32_t)bufW / 2 - scaledW / 2);

    int targetY = (int)((int32_t)bufH / 2 - scaledH / 2) + DOG_Y_OFFSET;
    int maxY = (int) bufH - scaledH;
    if (maxY < 0) maxY = 0;
    if (targetY < 0) targetY = 0;
    if (targetY > maxY) targetY = maxY;

    int startY = -scaledH;
    int dogY = (int) lroundf((float) startY + ((float) (targetY - startY) * progress * 0.9));
    if (dogY < startY) dogY = startY;
    if (dogY > targetY) dogY = targetY;

    const uint8_t* framePixels = gDogSprite.pixels +
        (size_t)(frameIndex * spriteW * spriteH * 4);

    for (int row = 0; row < spriteH; row++) {
        for (int col = 0; col < spriteW; col++) {
            const uint8_t* sp = framePixels + (row * spriteW + col) * 4;
            uint8_t sr = sp[0], sg = sp[1], sb = sp[2], sa = sp[3];
            if (sa == 0 || (sr == 0 && sg == 0 && sb == 0)) continue;
            uint32_t packed = ((uint32_t) sr << 24) | ((uint32_t) sg << 16) |
                              ((uint32_t) sb <<  8) | 0xFFu;
            for (int sy = 0; sy < scale; sy++) {
                int dstY = dogY + row * scale + sy;
                if (dstY < 0 || (uint32_t) dstY >= bufH) continue;
                for (int sx = 0; sx < scale; sx++) {
                    int dstX = dogX + col * scale + sx;
                    if (dstX < 0 || (uint32_t) dstX >= bufW) continue;
                    pixels[(uint32_t) dstY * pitch + (uint32_t) dstX] = packed;
                }
            }
        }
    }
}

static void fillRectLinear(uint32_t* pixels, uint32_t pitch,
                           uint32_t x, uint32_t y,
                           uint32_t w, uint32_t h,
                           uint8_t r, uint8_t g, uint8_t b) {
    uint32_t color = ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | 0xFFu;
    for (uint32_t row = y; row < y + h; row++) {
        for (uint32_t col = x; col < x + w; col++) {
            pixels[row * pitch + col] = color;
        }
    }
}

static void drawLoadingBarToBuffer(GX2ColorBuffer* buffer, float progress) {
    if (buffer == NULL) return;

    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;

    uint32_t bw = buffer->surface.width;
    uint32_t bh = buffer->surface.height;

    GX2Surface linear;
    memset(&linear, 0, sizeof(linear));
    linear.dim       = GX2_SURFACE_DIM_TEXTURE_2D;
    linear.width     = bw;
    linear.height    = bh;
    linear.depth     = 1;
    linear.mipLevels = 1;
    linear.format    = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    linear.tileMode  = GX2_TILE_MODE_LINEAR_ALIGNED;
    linear.use       = GX2_SURFACE_USE_COLOR_BUFFER;
    GX2CalcSurfaceSizeAndAlignment(&linear);

    void* mem = MEMAllocFromDefaultHeapEx(linear.imageSize, linear.alignment);
    if (mem == NULL) return;
    linear.image = mem;

    uint32_t pitch = linear.pitch; // in pixels, aligned
    uint32_t* pixels = (uint32_t*) mem;

    // Background
    fillRectLinear(pixels, pitch, 0, 0, bw, bh, 0, 0, 0);

    // Bar geometry
    uint32_t barW = bw * 2u / 3u;
    uint32_t barH = bh / 18u;
    if (barW < 64u) barW = bw > 64u ? bw - 16u : bw;
    if (barH < 8u)  barH = 8u;
    uint32_t barX = (bw > barW) ? (bw - barW) / 2u : 0u;
    uint32_t barY = (bh * 4u) / 5u;
    if (barY + barH >= bh) barY = bh > barH + 8u ? bh - barH - 8u : 0u;

    uint32_t border = 3u;
    uint32_t trackX = barX + border;
    uint32_t trackY = barY + border;
    uint32_t trackW = barW > border * 2u ? barW - border * 2u : barW;
    uint32_t trackH = barH > border * 2u ? barH - border * 2u : barH;
    uint32_t fillW  = (uint32_t)((float)trackW * progress);
    if (progress > 0.0f && fillW == 0u) fillW = 1u;
    if (fillW > trackW) fillW = trackW;

    fillRectLinear(pixels, pitch, barX,   barY,   barW,  barH,  204, 179,  61); // gold border
    fillRectLinear(pixels, pitch, trackX, trackY, trackW, trackH, 26,  26,  36); // dark trough
    if (fillW > 0u)
        fillRectLinear(pixels, pitch, trackX, trackY, fillW, trackH, 250, 194,  56); // bright fill

    // draw the annoying dog rolling down from top to center as progress increases.
    blitDogFrame(pixels, pitch, bw, bh, progress);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU, mem, linear.imageSize);
    GX2CopySurface(&linear, 0, 0, &buffer->surface, 0, 0);
    GX2DrawDone();

    MEMFreeToDefaultHeap(mem);
}

static void presentStartupFrame(uint8_t r, uint8_t g, uint8_t b) {
    GX2ColorBuffer* tv = WHBGfxGetTVColourBuffer();
    GX2ColorBuffer* drc = WHBGfxGetDRCColourBuffer();
    GX2ContextState* tvContext = WHBGfxGetTVContextState();
    GX2ContextState* drcContext = WHBGfxGetDRCContextState();
    if (tv == NULL || drc == NULL || tvContext == NULL || drcContext == NULL) {
        return;
    }

    float rf = (float) r / 255.0f;
    float gf = (float) g / 255.0f;
    float bf = (float) b / 255.0f;

    GX2SetContextState(tvContext);
    GX2ClearColor(tv, rf, gf, bf, 1.0f);
    GX2CopyColorBufferToScanBuffer(tv, GX2_SCAN_TARGET_TV);

    GX2SetContextState(drcContext);
    GX2ClearColor(drc, rf, gf, bf, 1.0f);
    GX2CopyColorBufferToScanBuffer(drc, GX2_SCAN_TARGET_DRC);

    GX2Flush();
    GX2SwapScanBuffers();
    GX2DrawDone();
}

static void presentLoadingProgress(float progress) {
    GX2ColorBuffer* tv = WHBGfxGetTVColourBuffer();
    GX2ColorBuffer* drc = WHBGfxGetDRCColourBuffer();
    GX2ContextState* tvContext = WHBGfxGetTVContextState();
    GX2ContextState* drcContext = WHBGfxGetDRCContextState();
    if (tv == NULL || drc == NULL || tvContext == NULL || drcContext == NULL) {
        return;
    }

    drawLoadingBarToBuffer(tv, progress);
    GX2SetContextState(tvContext);
    GX2CopyColorBufferToScanBuffer(tv, GX2_SCAN_TARGET_TV);

    drawLoadingBarToBuffer(drc, progress);
    GX2SetContextState(drcContext);
    GX2CopyColorBufferToScanBuffer(drc, GX2_SCAN_TARGET_DRC);

    GX2Flush();
    GX2SwapScanBuffers();
    GX2DrawDone();
}

static void dataWinProgressCallback(
    const char* chunkName,
    int chunkIndex,
    int totalChunks,
    DataWin* dataWin,
    void* userData
) {
    (void) chunkName;
    (void) dataWin;
    WiiULoadingState* state = (WiiULoadingState*) userData;
    if (state == NULL) return;
    OSLockMutex(&state->mutex);
    if (chunkIndex == state->lastChunkIndex) {
        OSUnlockMutex(&state->mutex);
        return;
    }
    state->lastChunkIndex = chunkIndex;
    OSUnlockMutex(&state->mutex);

    float parseProgress = totalChunks > 0 ? (float) (chunkIndex + 1) / (float) totalChunks : 0.0f;
    if (parseProgress < 0.0f) parseProgress = 0.0f;
    if (parseProgress > 1.0f) parseProgress = 1.0f;

    setLoadingProgress(state, 0.10f + parseProgress * 0.65f);
}

int main(int argc, char* argv[]) {
    bool loadingThreadJoined = false;
    bool loadingThreadStarted = false;
    bool loadingThreadDetached = false;
    DataWin* dataWin = NULL;
    WiiUFileSystem* fileSystem = NULL;
    Runner* runner = NULL;
    Renderer* renderer = NULL;
    WiiUAudioSystem* audio = NULL;
    char* dataWinPath = NULL;
    void* loadingThreadStack = NULL;
    WiiULoadingState loadingState;
    memset(&loadingState, 0, sizeof(loadingState));
    OSThread loadingThread;
    OSThread diagThread;
    void* diagStack = NULL;
    bool diagThreadStarted = false;

    WHBProcInit();
    gDiagMainThread = OSGetCurrentThread();
    openBootLog();
    bootLog("stage: after WHBProcInit");
    // main=%p lets the addresses in a crash report be matched to the .elf.
    WHBAddLogHandler(crashLogHandler);
    char crashLine[96];
    snprintf(crashLine, sizeof(crashLine), "stage: beta14 crash handler %s main=%p",
        WHBInitCrashHandler() ? "installed" : "FAILED", (void*) main);
    bootLog(crashLine);

    if (!WHBGfxInit()) {
        bootLog("stage: WHBGfxInit failed");
        WHBProcShutdown();
        return 1;
    }
    bootLog("stage: after WHBGfxInit");
    presentStartupFrame(0, 0, 0);
    presentLoadingProgress(0.02f);

    dogSprite_load();

    VPADInit();
    WPADInit();
    WPADEnableURCC(true);
    KPADInit();
    bootLog("stage: input init complete");
    presentLoadingProgress(0.05f);

    dataWinPath = argc > 1 ? strdup(argv[1]) : buildDefaultDataWinPath(argv[0]);
    if (gBootLogFd >= 0) {
        char pathBuffer[768];
        snprintf(pathBuffer, sizeof(pathBuffer), "data.win path: %s", dataWinPath);
        bootLog(pathBuffer);
    }

    OSInitMutexEx(&loadingState.mutex, "cinnamon-loading");
    loadingState.progress = 0.05f;
    loadingState.lastChunkIndex = -1;
    loadingState.dataWinPath = dataWinPath;

    enum { WIIU_LOADING_THREAD_STACK_SIZE = 256 * 1024 };
    int loadingThreadResult = 0;
    loadingThreadStack = MEMAllocFromDefaultHeapEx(WIIU_LOADING_THREAD_STACK_SIZE, 16);

    gLoadingAnimationStartTime = OSGetTime();
    bootLog("stage: before loading worker create");
    if (loadingThreadStack != NULL &&
        OSCreateThread(
            &loadingThread,
            loadingWorkerThreadMain,
            0,
            (char*) &loadingState,
            (uint8_t*) loadingThreadStack + WIIU_LOADING_THREAD_STACK_SIZE,
            WIIU_LOADING_THREAD_STACK_SIZE,
            16,
            OS_THREAD_ATTRIB_AFFINITY_ANY
        )) {
        OSSetThreadName(&loadingThread, "cinnamon-loader");
        OSResumeThread(&loadingThread);
        loadingThreadStarted = true;
        bootLog("stage: loading worker started");
    } else {
        bootLog("stage: loading worker create failed");
        if (loadingThreadStack != NULL) {
            MEMFreeToDefaultHeap(loadingThreadStack);
            loadingThreadStack = NULL;
        }
        loadingThreadResult = loadingWorkerThreadMain(0, &loadingState);
    }

    while (WHBProcIsRunning()) {
        float progress = getLoadingProgress(&loadingState);
        bool completed = false;
        bool failed = false;

        OSLockMutex(&loadingState.mutex);
        completed = loadingState.completed;
        failed = loadingState.failed;
        OSUnlockMutex(&loadingState.mutex);

        presentLoadingProgress(progress);
        if (completed || failed) break;
        OSSleepTicks(OSMicrosecondsToTicks(83333));
    }

    if (!WHBProcIsRunning()) {
        goto shutdown;
    }

    if (loadingThreadStarted) {
        OSJoinThread(&loadingThread, &loadingThreadResult);
        loadingThreadJoined = true;
    }
    if (loadingThreadStack != NULL) {
        MEMFreeToDefaultHeap(loadingThreadStack);
        loadingThreadStack = NULL;
    }

    if (loadingState.failed || loadingThreadResult != 0 ||
        loadingState.dataWin == NULL || loadingState.vm == NULL ||
        loadingState.fileSystem == NULL || loadingState.runner == NULL) {
        bootLog("stage: loading worker failed");
        goto shutdown;
    }

    dataWin = loadingState.dataWin;
    fileSystem = loadingState.fileSystem;
    runner = loadingState.runner;
    loadingState.dataWin = NULL;
    loadingState.fileSystem = NULL;
    loadingState.runner = NULL;
    loadingState.vm = NULL; // ownership transferred to runner via Runner_create

    renderer = WiiURenderer_create();
    bootLog("stage: after WiiURenderer_create");
    renderer->vtable->init(renderer, dataWin);
    bootLog("stage: after renderer init");
    runner->renderer = renderer;

    audio = WiiUAudioSystem_create();
    audio->base.vtable->init((AudioSystem*) audio, dataWin, (FileSystem*) fileSystem);
    runner->audioSystem = (AudioSystem*) audio;
    bootLog("stage: after audio init");

    bootLog("stage: before Runner_initFirstRoom");
    Runner_initFirstRoom(runner);
    bootLog("stage: after Runner_initFirstRoom");

    OSTime lastFrameTime = OSGetTime();
    OSTime previousTimingEnd = 0;
    WiiUFrameTiming frameTiming = {0};
    uint32_t perfFrameCount = 0;
    double perfVmMs = 0.0;
    double perfRenderMs = 0.0;
    bool firstFrameTracePending = true;
    WiiUInputState inputState;
    memset(&inputState, 0, sizeof(inputState));
    bootLog("stage: beta12 allocation probes and GPU wait diagnostics enabled");
    bootLog("stage: before main loop");
    enum { DIAG_STACK_SIZE = 64 * 1024 };
    if (gBootLogFd >= 0) {
        diagStack = MEMAllocFromDefaultHeapEx(DIAG_STACK_SIZE, 16);
        if (diagStack != NULL && OSCreateThread(&diagThread, diagWorkerMain, 0, NULL,
                (uint8_t*) diagStack + DIAG_STACK_SIZE, DIAG_STACK_SIZE, 8,
                OS_THREAD_ATTRIB_AFFINITY_ANY)) {
            diagThreadStarted = true;
            OSSetThreadName(&diagThread, "cinnamon-diag");
            OSResumeThread(&diagThread);
            bootLog("wiiu_watchdog: started");
        } else {
            bootLog("wiiu_watchdog: could not start");
        }
    }

    bool audioHandlerLogged = false;

    bootLog("stage: beta26 gameplay log buffered in memory");
    __atomic_store_n(&gLogBuffered, 1, __ATOMIC_RELEASE);

    while (WHBProcIsRunning()) {
        if (!audioHandlerLogged) {
            int audioHandler = __atomic_load_n(&gAudioCrashHandler, __ATOMIC_ACQUIRE);
            if (audioHandler != 0) {
                bootLog(audioHandler > 0 ? "stage: beta15 audio thread crash handler installed"
                                         : "stage: beta15 audio thread crash handler FAILED");
                audioHandlerLogged = true;
            }
        }

        if (runner == NULL) {
            bootLog("stage: runner null before main loop");
            break;
        }
        if (runner->shouldExit) {
            bootLog("stage: runner requested exit before frame");
            break;
        }

        __atomic_store_n(&gDiagRoom, runner->currentRoomIndex, __ATOMIC_RELAXED);
        WiiUDiag_stage("input");
        OSTime frameStartTime = OSGetTime();
        int32_t timingFromRoom = runner->currentRoomIndex;
        bool desiredKeys[GML_KEY_COUNT];
        memset(desiredKeys, 0, sizeof(desiredKeys));

        VPADStatus vpadStatus;
        VPADReadError error;
        memset(&vpadStatus, 0, sizeof(vpadStatus));
        if (VPADRead(VPAD_CHAN_0, &vpadStatus, 1, &error) > 0 && error == VPAD_READ_SUCCESS) {
            accumulateButtonsToDesiredKeys(desiredKeys, runner->keyboard, vpadStatus.hold);
            accumulateDirectionalInputToDesiredKeys(desiredKeys, &inputState, runner->keyboard, vpadStatus.hold, &vpadStatus);
        }

        repeat(7, channel) {
            KPADStatus kpadStatus;
            KPADError kpadError = KPAD_ERROR_OK;
            memset(&kpadStatus, 0, sizeof(kpadStatus));

            if (KPADReadEx((KPADChan) channel, &kpadStatus, 1, &kpadError) <= 0 || kpadError != KPAD_ERROR_OK) {
                continue;
            }

            switch (kpadStatus.extensionType) {
                case WPAD_EXT_CORE:
                case WPAD_EXT_MPLUS:
                    accumulateWiimoteButtonsToDesiredKeys(desiredKeys, runner->keyboard, kpadStatus.hold);
                    break;
                case WPAD_EXT_PRO_CONTROLLER:
                    accumulateProButtonsToDesiredKeys(desiredKeys, runner->keyboard, kpadStatus.pro.hold);
                    accumulateProDirectionalInputToDesiredKeys(
                        desiredKeys,
                        &inputState,
                        runner->keyboard,
                        kpadStatus.pro.hold,
                        &kpadStatus
                    );
                    break;
                case WPAD_EXT_CLASSIC:
                case WPAD_EXT_MPLUS_CLASSIC:
                    accumulateClassicButtonsToDesiredKeys(desiredKeys, runner->keyboard, kpadStatus.classic.hold);
                    accumulateClassicDirectionalInputToDesiredKeys(
                        desiredKeys,
                        &inputState,
                        runner->keyboard,
                        kpadStatus.classic.hold,
                        &kpadStatus
                    );
                    break;
            }
        }

        syncDesiredKeysToKeyboard(&inputState, runner->keyboard, desiredKeys);

        OSTime vmStart = OSGetTime();
        if (firstFrameTracePending) bootLog("frame: before Runner_step");
        WiiUDiag_stage("Runner_step");
        Runner_step(runner);
        if (firstFrameTracePending) bootLog("frame: after Runner_step");
        __atomic_store_n(&gDiagRoom, runner->currentRoomIndex, __ATOMIC_RELAXED);
        WiiUDiag_stage("after Runner_step");
        OSTime vmEnd = OSGetTime();
        perfVmMs += elapsedMs(vmStart, vmEnd);

        float deltaTime = (float) OSTicksToMicroseconds(frameStartTime - lastFrameTime) / 1000000.0f;
        if (deltaTime < 0.0f) deltaTime = 0.0f;
        if (deltaTime > 0.1f) deltaTime = 0.1f;

        OSTime audioStart = OSGetTime();
        if (runner->audioSystem != NULL) {
            if (firstFrameTracePending) bootLog("frame: before audio update");
            WiiUDiag_stage("audio update");
            runner->audioSystem->vtable->update(runner->audioSystem, deltaTime);
            if (firstFrameTracePending) bootLog("frame: after audio update");
        }

        OSTime audioEnd = OSGetTime();
        Gen8* gen8 = &dataWin->gen8;
        int32_t nativeGameW = (int32_t) gen8->defaultWindowWidth;
        int32_t nativeGameH = (int32_t) gen8->defaultWindowHeight;
        int32_t gameW = clampRenderDimension(nativeGameW, 640, nativeGameW > 0 ? nativeGameW : 640);
        int32_t gameH = clampRenderDimension(nativeGameH, 480, nativeGameH > 0 ? nativeGameH : 480);
        float portScaleX = nativeGameW > 0 ? (float) gameW / (float) nativeGameW : 1.0f;
        float portScaleY = nativeGameH > 0 ? (float) gameH / (float) nativeGameH : 1.0f;

        OSTime renderStart = OSGetTime();

        if (!WHBProcIsRunning()) {
            perfRenderMs += elapsedMs(renderStart, OSGetTime());
            RunnerKeyboard_beginFrame(runner->keyboard);
            break;
        }

        if (firstFrameTracePending) bootLog("frame: before beginFrame");
        WiiUDiag_stage("beginFrame");
        WiiURenderer_setClearColor((WiiURenderer*) renderer, runner->drawBackgroundColor ? runner->backgroundColor : 0x000000);
        renderer->vtable->beginFrame(renderer, gameW, gameH, gameW, gameH);
        if (firstFrameTracePending) bootLog("frame: after beginFrame");

        OSTime drawStart = OSGetTime();
        WiiUDiag_stage("draw views");
        Room* activeRoom = runner->currentRoom;
        bool viewsEnabled = (activeRoom->flags & 1) != 0;
        bool anyViewRendered = false;

        if (viewsEnabled) {
            repeat(8, vi) {
                if (!activeRoom->views[vi].enabled) continue;

                runner->viewCurrent = vi;
                renderer->vtable->beginView(
                    renderer,
                    activeRoom->views[vi].viewX,
                    activeRoom->views[vi].viewY,
                    activeRoom->views[vi].viewWidth,
                    activeRoom->views[vi].viewHeight,
                    (int32_t) lroundf((float) activeRoom->views[vi].portX * portScaleX),
                    (int32_t) lroundf((float) activeRoom->views[vi].portY * portScaleY),
                    (int32_t) lroundf((float) activeRoom->views[vi].portWidth * portScaleX),
                    (int32_t) lroundf((float) activeRoom->views[vi].portHeight * portScaleY),
                    runner->viewAngles[vi]
                );
                Runner_draw(runner);
                renderer->vtable->endView(renderer);
                anyViewRendered = true;
            }
        }

        if (!anyViewRendered) {
            runner->viewCurrent = 0;
            if (firstFrameTracePending) bootLog("frame: before Runner_draw");
            renderer->vtable->beginView(renderer, 0, 0, gameW, gameH, 0, 0, gameW, gameH, 0.0f);
            Runner_draw(runner);
            renderer->vtable->endView(renderer);
            if (firstFrameTracePending) bootLog("frame: after Runner_draw");
        }

        OSTime presentStart = OSGetTime();
        runner->viewCurrent = 0;
        if (firstFrameTracePending) bootLog("frame: before endFrame");
        WiiUDiag_stage("endFrame");
        renderer->vtable->endFrame(renderer);
        if (firstFrameTracePending) bootLog("frame: after endFrame");
        OSTime renderEnd = OSGetTime();
        perfRenderMs += elapsedMs(renderStart, renderEnd);

        RunnerKeyboard_beginFrame(runner->keyboard);
        if (firstFrameTracePending) {
            bootLog("frame: first frame complete");
            firstFrameTracePending = false;
        }

        perfFrameCount++;
        if (perfFrameCount >= 60) {
            perfFrameCount = 0;
            perfVmMs = 0.0;
            perfRenderMs = 0.0;
        }

        uint32_t diagFrame = __atomic_add_fetch(&gDiagFrame, 1, __ATOMIC_RELEASE);
        if (gBootLogFd >= 0 && (diagFrame == 1 || diagFrame % 300 == 0 ||
                timingFromRoom != runner->currentRoomIndex)) {
            diagMemorySnapshot(runner, (WiiURenderer*) renderer, diagFrame);
        }
        WiiUDiag_stage("frame sleep / next loop");
        OSTime frameEndTime = OSGetTime();
        double frameElapsedMs = elapsedMs(frameStartTime, frameEndTime);
        double targetFrameMs = 1000.0 / ((runner->currentRoom != NULL && runner->currentRoom->speed > 0)
            ? (double) runner->currentRoom->speed
            : 30.0);
        if (frameElapsedMs < targetFrameMs) {
            useconds_t remainingUs = (useconds_t)((targetFrameMs - frameElapsedMs) * 1000.0);
            if (remainingUs > 0) usleep(remainingUs);
            lastFrameTime = OSGetTime();
        } else {
            lastFrameTime = frameEndTime;
        }

        // Do not change the existing pacing or audio delta-time calculation.
        OSTime timingEnd = OSGetTime();
        if (gBootLogFd >= 0) {
            double ms[TIMING_COUNT] = {0};
            ms[TIMING_INPUT] = elapsedMs(frameStartTime, vmStart);
            ms[TIMING_VM] = elapsedMs(vmStart, vmEnd);
            ms[TIMING_AUDIO] = elapsedMs(audioStart, audioEnd);
            ms[TIMING_BEGIN] = elapsedMs(renderStart, drawStart);
            ms[TIMING_DRAW] = elapsedMs(drawStart, presentStart);
            ms[TIMING_PRESENT] = elapsedMs(presentStart, renderEnd);
            ms[TIMING_WORK] = frameElapsedMs;
            ms[TIMING_OTHER] = frameElapsedMs - ms[TIMING_INPUT] - ms[TIMING_VM]
                - ms[TIMING_AUDIO] - ms[TIMING_BEGIN] - ms[TIMING_DRAW]
                - ms[TIMING_PRESENT];
            if (ms[TIMING_OTHER] < 0.0) ms[TIMING_OTHER] = 0.0;
            ms[TIMING_WAIT] = elapsedMs(frameEndTime, timingEnd);
            ms[TIMING_TOTAL] = elapsedMs(frameStartTime, timingEnd);
            // Includes previous diagnostic write and outer loop scheduling.
            ms[TIMING_GAP] = previousTimingEnd
                ? elapsedMs(previousTimingEnd, frameStartTime) : 0.0;
            previousTimingEnd = timingEnd;
            recordFrameTiming(&frameTiming, timingFromRoom, runner->currentRoomIndex,
                targetFrameMs, ms);
        }
    }
    extern void Runner_flushDrawProfile(void);
    Runner_flushDrawProfile();
    flushFrameTiming(&frameTiming);


shutdown:
    __atomic_store_n(&gDiagStop, 1, __ATOMIC_RELEASE);
    if (diagThreadStarted) {
        int diagResult = 0;
        OSJoinThread(&diagThread, &diagResult);
    }
    if (diagStack != NULL) MEMFreeToDefaultHeap(diagStack);
    // Back to direct writes, so a hang during shutdown still leaves a trail.
    __atomic_store_n(&gLogBuffered, 0, __ATOMIC_RELEASE);
    logRingFlush();
    bootLog("shutdown: begin");

    if (audio != NULL) {
        bootLog("shutdown: before audio destroy");
        audio->base.vtable->destroy((AudioSystem*) audio);
        audio = NULL;
        bootLog("shutdown: after audio destroy");
    }


    if (loadingThreadStarted && !loadingThreadJoined) {
        bootLog("shutdown: before loading thread detach");
        OSDetachThread(&loadingThread);
        bootLog("shutdown: after loading thread detach");
    }

    if (ProcUIInForeground()) {
        bootLog("shutdown: before GX2DrawDone [fg]");
        GX2DrawDone();
        bootLog("shutdown: after GX2DrawDone");
        WHBGfxShutdown();
        bootLog("shutdown: after WHBGfxShutdown");
    } else {
        bootLog("shutdown: GX2Shutdown [bg]");
        GX2Shutdown();
        bootLog("shutdown: after GX2Shutdown");
    }

    bootLog("shutdown: before WHBProcShutdown");
    if (gBootLogFd >= 0) {
        close(gBootLogFd);
        gBootLogFd = -1;
    }
    WHBUnmountSdCard();
    WHBProcShutdown();
    return 0;
}
