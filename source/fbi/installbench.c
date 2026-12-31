#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include <3ds.h>

#include "installbench.h"
#include "../core/core.h"

#define INSTALLBENCH_AHEAD_MAX 8
#define INSTALLBENCH_STACK 0x4000

typedef struct {
    const installbench_options* o;
    Handle input;
    Handle output;
    u64 size;

    u8* bufs[INSTALLBENCH_AHEAD_MAX];
    u32 sizes[INSTALLBENCH_AHEAD_MAX];
    u32 count;
    LightSemaphore full;
    LightSemaphore empty;

    u64 readTicks;
    u64 writeTicks;
    u64 finishTicks;
    u64 slowest;
    volatile Result readRes;
    volatile bool stop;
    Result res;
} installbench;

static Result installbench_read(installbench* b, u64 offset, u32 index) {
    u32 want = b->size - offset > b->o->chunk ? b->o->chunk : (u32) (b->size - offset);
    u32 got = 0;
    u64 start = svcGetSystemTick();
    Result res = FSFILE_Read(b->input, &got, offset, b->bufs[index], want);
    b->readTicks += svcGetSystemTick() - start;
    b->sizes[index] = got;
    return R_SUCCEEDED(res) && got != want ? R_APP_IO_ERROR : res;
}

static void installbench_reader(void* arg) {
    installbench* b = (installbench*) arg;
    u32 index = 0;
    for(u64 offset = 0; offset < b->size && !b->stop; offset += b->o->chunk) {
        LightSemaphore_Acquire(&b->empty, 1);
        if(b->stop) {
            break;
        }

        Result res = installbench_read(b, offset, index);
        b->readRes = res;
        LightSemaphore_Release(&b->full, 1);
        if(R_FAILED(res)) {
            break;
        }

        index = (index + 1) % b->count;
    }
}

static void installbench_writer(void* arg) {
    installbench* b = (installbench*) arg;
    u32 index = 0;
    for(u64 offset = 0; offset < b->size;) {
        if(b->o->ahead > 0) {
            LightSemaphore_Acquire(&b->full, 1);
            b->res = b->readRes;
        } else {
            b->res = installbench_read(b, offset, index);
        }

        if(R_FAILED(b->res)) {
            break;
        }

        u32 written = 0;
        u64 start = svcGetSystemTick();
        b->res = FSFILE_Write(b->output, &written, offset, b->bufs[index], b->sizes[index], 0);
        u64 ticks = svcGetSystemTick() - start;
        b->writeTicks += ticks;
        b->slowest = ticks > b->slowest ? ticks : b->slowest;
        if(R_FAILED(b->res) || written != b->sizes[index]) {
            b->res = R_FAILED(b->res) ? b->res : R_APP_IO_ERROR;
            break;
        }

        offset += written;
        if(b->o->ahead > 0) {
            LightSemaphore_Release(&b->empty, 1);
        }

        index = (index + 1) % b->count;
    }

    u64 start = svcGetSystemTick();
    if(R_SUCCEEDED(b->res)) {
        b->res = AM_FinishCiaInstall(b->output);
    } else {
        AM_CancelCIAInstall(b->output);
    }

    b->finishTicks = svcGetSystemTick() - start;
}

static void installbench_delete() {
    AM_DeleteTitle(MEDIATYPE_SD, INSTALLBENCH_TITLE);
    AM_DeleteTicket(INSTALLBENCH_TITLE);
    AM_QueryAvailableExternalTitleDatabase(NULL);
}

bool installbench_run(const char* path, const installbench_options* options, char* out, size_t outSize) {
    installbench b;
    memset(&b, 0, sizeof(b));
    b.o = options;
    b.count = options->ahead > 0 ? options->ahead : 1;
    if(options->chunk == 0 || b.count > INSTALLBENCH_AHEAD_MAX) {
        snprintf(out, outSize, "bad options");
        return false;
    }

    AM_TitleInfo info;
    memset(&info, 0, sizeof(info));
    FS_Path* fsPath = fs_make_path_utf8(path);
    Result res = fsPath == NULL ? R_APP_OUT_OF_MEMORY : FSUSER_OpenFileDirectly(&b.input, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""), *fsPath, FS_OPEN_READ, 0);
    fs_free_path_utf8(fsPath);
    if(R_FAILED(res) || R_FAILED(res = FSFILE_GetSize(b.input, &b.size)) || R_FAILED(res = AM_GetCiaFileInfo(MEDIATYPE_SD, &info, b.input))
       || info.titleID != INSTALLBENCH_TITLE) {
        snprintf(out, outSize, "not a CIA of the test title (%08lX, %016llX)", res, info.titleID);
        if(b.input != 0) {
            FSFILE_Close(b.input);
        }

        return false;
    }

    for(u32 i = 0; i < b.count; i++) {
        if((b.bufs[i] = (u8*) memalign(0x1000, options->chunk)) == NULL) {
            res = R_APP_OUT_OF_MEMORY;
        }
    }

    installbench_delete();
    Result prioritySession = 0;
    Result priorityOut = 0;
    u32 before = 0;
    FSUSER_GetPriority(&before);
    if(R_SUCCEEDED(res) && R_SUCCEEDED(res = AM_StartCiaInstall(MEDIATYPE_SD, &b.output))) {
        if(options->priority != 0) {
            prioritySession = FSUSER_SetPriority((u32) options->priority);
            FSFILE_SetPriority(b.input, (u32) options->priority);
            priorityOut = FSFILE_SetPriority(b.output, (u32) options->priority);
        }

        LightSemaphore_Init(&b.full, 0, INSTALLBENCH_AHEAD_MAX);
        LightSemaphore_Init(&b.empty, b.count, INSTALLBENCH_AHEAD_MAX);
        u64 start = svcGetSystemTick();
        Thread reader = NULL;
        if(options->ahead > 0) {
            reader = threadCreate(installbench_reader, &b, INSTALLBENCH_STACK, 0x31, -2, false);
        }

        if(options->ahead > 0 && reader == NULL) {
            AM_CancelCIAInstall(b.output);
            res = R_APP_THREAD_CREATE_FAILED;
        } else {
            Thread writer = options->core >= 0 ? threadCreate(installbench_writer, &b, INSTALLBENCH_STACK, 0x18, options->core, false) : NULL;
            if(writer != NULL) {
                threadJoin(writer, U64_MAX);
                threadFree(writer);
            } else {
                installbench_writer(&b);
            }

            res = b.res;
        }

        u64 total = svcGetSystemTick() - start;
        if(reader != NULL) {
            b.stop = true;
            LightSemaphore_Release(&b.empty, 1);
            threadJoin(reader, U64_MAX);
            threadFree(reader);
        }

        FSUSER_SetPriority(before);
        double ms = CPU_TICKS_PER_MSEC;
        snprintf(out, outSize, "%.0f KB/s: %.0f ms, read %.0f, write %.0f, finish %.0f, slowest write %.0f, priority %08lX %08lX, result %08lX",
                 b.size / 1024.0 / (total / ms / 1000), total / ms, b.readTicks / ms, b.writeTicks / ms, b.finishTicks / ms, b.slowest / ms,
                 prioritySession, priorityOut, res);
    } else {
        snprintf(out, outSize, "could not start: %08lX", res);
    }

    for(u32 i = 0; i < b.count; i++) {
        free(b.bufs[i]);
    }

    FSFILE_Close(b.input);
    installbench_delete();
    return R_SUCCEEDED(res);
}
