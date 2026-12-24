#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <3ds.h>
#include <mbedtls/sha256.h>

#include "action.h"
#include "../resources.h"
#include "../task/uitask.h"
#include "../selftest.h"
#include "../transfer.h"
#include "../udslink.h"
#include "ciacerts.h"
#include "../../core/core.h"

// Builds a CIA from an installed CTR title.
//
// fs:USER only hands out a title's RomFS and banner; the raw contents (NCCH as
// installed: SD layer off, title key layer already removed at install) are only
// open to FSPXI, the service the fs module talks to Process9 with. Luma3DS lets
// a process share fs's session to it (svcControlService). The CIA then carries:
// - the certificate chain, read from nand:/dbs/certs.db;
// - a ticket made here (all contents, empty title key, no signature);
// - a TMD made here: the title's contents with their real hashes, marked as not
//   encrypted, no signature;
// - the contents, and the title's SMDH as meta when it has one.
// Installing it needs signature patches (Luma3DS has them).
//
// A DSiWare title is no NCCH: its SRL lies as it is in the TWL NAND (/title/<high>/<low>/content/<id>.app), which
// fs:USER does open, so neither FSPXI nor Luma3DS is needed to read it. Its CIA has no meta (there is no SMDH), and its
// TMD says the sizes of both saves and the SRL's flag, from the SRL's own header.

#define CIA_HEADER_SIZE 0x2020
#define CIA_CERT_SIZE 0xA00
#define CIA_TICKET_SIZE 0x350
#define CIA_META_SIZE 0x3AC0
#define CIA_ALIGN(x) (((x) + 0x3F) & ~((u64) 0x3F))

#define TMD_HEADER_SIZE 0xB04
#define TMD_CHUNK_SIZE 0x30

#define ARCHIVE_TITLE_ACCESS ((FS_ArchiveID) 0x2345678A)

typedef struct export_cia_data_s {
    title_info* title;

    char path[FILE_PATH_MAX];

    Handle pxiHandle;
    FSPXI_Archive pxiArchive;
    bool pxiArchiveOpen;
    FSPXI_File pxiFile;

    // A DSiWare title: its contents are files of the TWL NAND.
    FS_Archive twlArchive;
    Handle twlFile;
    u32 twlPrivateSaveSize;
    u8 twlFlag;

    Handle ciaHandle;

    u32 contentCount;
    AM_ContentInfo* contents;
    u8 (*hashes)[0x20];
    u64 contentsOffset;
    u64 contentOffset;
    u64 tmdOffset;
    u32 tmdSize;

    mbedtls_sha256_context sha;

    // The block being written and hashed while the next one is read.
    u8* jobBuffer;
    u32 jobSize;
    u64 jobOffset;
    Thread writer;
    Thread hasher;
    Result writeResult;

    // Known from a title package instead of asked of the system.
    bool saveSizeKnown;
    u32 saveSize;

    // Sending a title as it is read (see the title package below).
    bool streaming;
    u8* streamHeader;
    u32 streamHeaderSize;
    LightLock pxiLock;   // The connections read in turn: the PXI session is one.

    // Receiving one: the package arrives in pieces, in any order.
    bool sink;
    bool sinkResume;   // The CIA file is there from an earlier try: keep what it has.
    title_info sinkTitle;
    u8* sinkHeader;
    u32 sinkHeaderSize;
    u64* sinkStarts;          // Where each content starts in the package.
    LightLock sinkLock;       // The CIA file is written by one thread at a time.
    volatile bool sinkReady;  // The header has been read and the CIA file made.
    volatile bool sinkFailed;
    bool sinkDone;
    volatile u64 sinkHashed;
    u64 sinkHashTotal;
    u64 sinkSize;   // The whole package, as the hello said.

    // Sending it as a CIA in order (issue #53): what comes before the contents and after them, made once they are hashed.
    u8* orderedHead;
    u32 orderedHeadSize;
    u8* orderedTail;
    u32 orderedTailSize;

    data_op_data exportInfo;
} export_cia_data;

// Luma3DS: svcControlService(SERVICEOP_STEAL_CLIENT_SESSION, &handle, name).
static __attribute__((naked)) Result action_export_cia_control_service(u32 op, Handle* out, const char* name) {
    __asm__ volatile("svc 0xB0\n\tbx lr");
}

static void action_export_cia_put16(u8* p, u16 v) {
    p[0] = (u8) (v >> 8);
    p[1] = (u8) v;
}

static void action_export_cia_put32(u8* p, u32 v) {
    p[0] = (u8) (v >> 24);
    p[1] = (u8) (v >> 16);
    p[2] = (u8) (v >> 8);
    p[3] = (u8) v;
}

static void action_export_cia_put64(u8* p, u64 v) {
    action_export_cia_put32(p, (u32) (v >> 32));
    action_export_cia_put32(p + 4, (u32) v);
}

static Result action_export_cia_write(export_cia_data* data, u64 offset, const void* buffer, u32 size) {
    u32 bytesWritten = 0;
    Result res = FSFILE_Write(data->ciaHandle, &bytesWritten, offset, buffer, size, 0);
    if(R_SUCCEEDED(res) && bytesWritten != size) {
        udslink_log("cia: only %u of %u bytes written at %llu\n", bytesWritten, size, offset);
        res = R_APP_IO_ERROR;
    } else if(R_FAILED(res)) {
        udslink_log("cia: write of %u bytes at %llu failed: %08lX\n", size, offset, res);
    }

    return res;
}

// ---- DSiWare ----

bool action_export_cia_is_dsiware(u64 titleId) {
    return (u32) (titleId >> 32) == 0x00048004;
}

static bool action_export_cia_twl(export_cia_data* data) {
    return action_export_cia_is_dsiware(data->title->titleId);
}

// A DSiWare title has a name and an icon to show, but no SMDH to put in the CIA.
static bool action_export_cia_has_meta(export_cia_data* data) {
    return data->title->hasMeta && !action_export_cia_twl(data);
}

static void action_export_cia_twl_dir(export_cia_data* data, char* out, size_t size) {
    snprintf(out, size, "/title/%08lx/%08lx/content/", (u32) (data->title->titleId >> 32), (u32) data->title->titleId);
}

static Result action_export_cia_twl_open(export_cia_data* data, u32 index, Handle* file) {
    char dir[64];
    char path[96];
    action_export_cia_twl_dir(data, dir, sizeof(dir));
    snprintf(path, sizeof(path), "%s%08lx.app", dir, data->contents[index].contentId);
    return FSUSER_OpenFile(file, data->twlArchive, fsMakePath(PATH_ASCII, path), FS_OPEN_READ, 0);
}

// A DSiWare title has one content, its program (index 0): the one .app of its folder. With several, their indexes would
// be a guess, so that is an error here and AM is asked.
static Result action_export_cia_twl_find_content(export_cia_data* data) {
    char dirPath[64];
    action_export_cia_twl_dir(data, dirPath, sizeof(dirPath));

    Handle dir = 0;
    Result res = FSUSER_OpenDirectory(&dir, data->twlArchive, fsMakePath(PATH_ASCII, dirPath));
    if(R_FAILED(res)) {
        return res;
    }

    u32 found = 0;
    AM_ContentInfo content;
    memset(&content, 0, sizeof(content));

    FS_DirectoryEntry entry;
    u32 read = 0;
    while(R_SUCCEEDED(res = FSDIR_Read(dir, &read, 1, &entry)) && read == 1) {
        char name[FILE_NAME_MAX] = {'\0'};
        utf16_to_utf8((uint8_t*) name, entry.name, FILE_NAME_MAX - 1);
        char* end = NULL;
        u32 id = (u32) strtoul(name, &end, 16);
        if(!(entry.attributes & FS_ATTRIBUTE_DIRECTORY) && end == name + 8 && strcasecmp(end, ".app") == 0) {
            content.contentId = id;
            content.size = entry.fileSize;
            found++;
        }
    }

    FSDIR_Close(dir);
    if(R_FAILED(res)) {
        return res;
    }

    if(found != 1) {
        udslink_log("cia: %lu contents in %s\n", found, dirPath);
        return R_APP_BAD_DATA;
    }

    data->contents = (AM_ContentInfo*) calloc(1, sizeof(AM_ContentInfo));
    data->hashes = calloc(1, 0x20);
    if(data->contents == NULL || data->hashes == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    data->contents[0] = content;
    data->contentCount = 1;
    return 0;
}

static Result action_export_cia_list_contents(export_cia_data* data);

// The TWL NAND, the title's contents, and what the TMD takes from the header of its program (the content of index 0).
static Result action_export_cia_twl_prepare(export_cia_data* data) {
    Result res = fs_open_archive(&data->twlArchive, ARCHIVE_NAND_TWL_FS, fsMakePath(PATH_EMPTY, ""));
    if(R_FAILED(res)) {
        data->twlArchive = 0;
        return res;
    }

    res = action_export_cia_twl_find_content(data);
    udslink_log("cia: DSiWare %016llX, its folder: %08lX\n", data->title->titleId, res);
    if(res == R_APP_BAD_DATA) {
        res = action_export_cia_list_contents(data);
        udslink_log("cia: AM lists %lu contents (%08lX)\n", data->contentCount, res);
    }

    if(R_FAILED(res)) {
        return res;
    }

    u32 program = 0;
    while(program < data->contentCount && data->contents[program].index != 0) {
        program++;
    }

    if(program == data->contentCount) {
        return R_APP_BAD_DATA;
    }

    Handle file = 0;
    if(R_FAILED(res = action_export_cia_twl_open(data, program, &file))) {
        return res;
    }

    u8 header[0x240];
    u32 bytesRead = 0;
    res = FSFILE_Read(file, &bytesRead, 0, header, sizeof(header));
    FSFILE_Close(file);
    if(R_SUCCEEDED(res) && bytesRead != sizeof(header)) {
        res = R_APP_BAD_DATA;
    }

    if(R_FAILED(res)) {
        return res;
    }

    memcpy(&data->saveSize, header + 0x238, sizeof(data->saveSize));
    memcpy(&data->twlPrivateSaveSize, header + 0x23C, sizeof(data->twlPrivateSaveSize));
    data->twlFlag = header[0x1C];
    data->saveSizeKnown = true;
    udslink_log("cia: DSiWare saves %lu and %lu, flag %02X\n", data->saveSize, data->twlPrivateSaveSize, data->twlFlag);
    return 0;
}

// ---- certificate chain ----

// The chain every CIA carries is the same on every retail console and public, so it
// is not taken from the console: its certs.db may hold another copy of the root
// certificate (a 2DS keeps it differently, and on a New 3DS the one found differed
// from the standard in 490 bytes, which AM refused with "cert signature or hash
// check failed").
static Result action_export_cia_read_certs(u8* out) {
    memcpy(out, CIA_CERT_CHAIN, CIA_CERT_SIZE);
    return 0;
}

// ---- ticket, TMD, meta ----

static void action_export_cia_make_ticket(export_cia_data* data, u8* tik) {
    static const u8 contentIndex[0x2C] = {
        0x00, 0x01, 0x00, 0x14, 0x00, 0x00, 0x00, 0xAC, 0x00, 0x00, 0x00, 0x14, 0x00, 0x01, 0x00, 0x14,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x84,
        0x00, 0x00, 0x00, 0x84, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };

    memset(tik, 0, CIA_TICKET_SIZE);
    action_export_cia_put32(tik, 0x10004);
    memset(tik + 4, 0xFF, 0x100);

    u8* body = tik + 0x140;
    strcpy((char*) body, "Root-CA00000003-XS0000000c");
    body[0x7C] = 1; // format version
    action_export_cia_put64(body + 0x9C, data->title->titleId);
    action_export_cia_put16(body + 0xA6, data->title->version);
    body[0xE1] = 1; // audit

    // Rights to every content.
    memcpy(body + 0x164, contentIndex, sizeof(contentIndex));
    memset(body + 0x164 + sizeof(contentIndex), 0xFF, 0x80);
}

// The save data size in the title's exheader (system info), which the TMD carries: HOME Menu makes the save from it
// the first time the title starts, so a CIA that says 0 installs and then fails to start (issue #73: HOME Menu stops
// with FS error C8804464). Process9 refuses exheader reads through FSPXI's title access (E0E046BE), so it is asked
// the way the loader asks it: PxiPM registers the title and hands its exheader out. The session is the loader's, shared
// through Luma3DS (svcControlService) like PxiFS0. A DLC has no exheader: 0.
static Result action_export_cia_exheader_save_size(u64 titleId, u32 mediaType, u32* out) {
    *out = 0;

    Handle pm = 0;
    Result res = action_export_cia_control_service(0, &pm, "PxiPM");
    if(R_FAILED(res)) {
        return res;
    }

    ExHeader_Info* exheader = (ExHeader_Info*) memalign(0x10, sizeof(ExHeader_Info));
    if(exheader == NULL) {
        svcCloseHandle(pm);
        return R_APP_OUT_OF_MEMORY;
    }

    Handle* session = pxiPmGetSessionHandle();
    Handle saved = *session;
    *session = pm;

    FS_ProgramInfo info;
    memset(&info, 0, sizeof(info));
    info.programId = titleId;
    info.mediaType = (FS_MediaType) mediaType;

    u64 programHandle = 0;
    if(R_SUCCEEDED(res = PXIPM_RegisterProgram(&programHandle, &info, &info))) {
        if(R_SUCCEEDED(res = PXIPM_GetProgramInfo(exheader, programHandle))) {
            u64 size = exheader->sci.system_info.savedata_size;
            *out = size <= 0xFFFFFFFF ? (u32) size : 0;
        }

        PXIPM_UnregisterProgram(programHandle);
    }

    *session = saved;
    svcCloseHandle(pm);
    free(exheader);
    return res;
}

// Into data->saveSize. Only an application (or a demo) must have it: its CIA would not start without it, so the export
// stops instead. Updates, DLC and system titles go on with 0 when it can not be read.
static Result action_export_cia_save_size(export_cia_data* data) {
    u32 saveSize = 0;
    Result res = action_export_cia_exheader_save_size(data->title->titleId, data->title->mediaType, &saveSize);
    udslink_log("cia: %016llX save size %lu (%08lX)\n", data->title->titleId, saveSize, res);

    u32 high = (u32) (data->title->titleId >> 32);
    if(R_FAILED(res) && (high == 0x00040000 || high == 0x00040002)) {
        return res;
    }

    data->saveSize = saveSize;
    data->saveSizeKnown = true;
    return 0;
}

// The padding between sections: SetSize leaves whatever the SD card held there,
// and two exports of one title should be the same file.
static Result action_export_cia_zero(export_cia_data* data, u64 start, u64 end) {
    static const u8 zeros[0x40] = {0};
    return end > start ? action_export_cia_write(data, start, zeros, (u32) (end - start)) : 0;
}

// The TMD (`data->tmdSize` bytes, zeroed) once every content's hash is known.
static void action_export_cia_build_tmd(export_cia_data* data, u8* tmd) {
    action_export_cia_put32(tmd, 0x10004);
    memset(tmd + 4, 0xFF, 0x100);

    u8* header = tmd + 0x140;
    strcpy((char*) header, "Root-CA00000003-CP0000000b");
    header[0x40] = 1; // format version
    action_export_cia_put64(header + 0x4C, data->title->titleId);
    action_export_cia_put32(header + 0x54, 0x40);

    u32 saveSize = data->saveSize;
    memcpy(header + 0x5A, &saveSize, sizeof(saveSize)); // little endian
    if(action_export_cia_twl(data)) {
        memcpy(header + 0x5E, &data->twlPrivateSaveSize, sizeof(data->twlPrivateSaveSize));
        header[0x66] = data->twlFlag;
    }

    action_export_cia_put16(header + 0x9C, data->title->version);
    action_export_cia_put16(header + 0x9E, (u16) data->contentCount);

    u8* infoRecords = tmd + 0x204;
    u8* chunks = tmd + TMD_HEADER_SIZE;
    for(u32 i = 0; i < data->contentCount; i++) {
        AM_ContentInfo* content = &data->contents[i];
        u8* chunk = chunks + i * TMD_CHUNK_SIZE;

        action_export_cia_put32(chunk, content->contentId);
        action_export_cia_put16(chunk + 4, content->index);
        // The contents leave the console without the title key layer.
        action_export_cia_put16(chunk + 6, content->type & ~AM_CONTENT_ENCRYPTED);
        action_export_cia_put64(chunk + 8, content->size);
        memcpy(chunk + 0x10, data->hashes[i], 0x20);
    }

    action_export_cia_put16(infoRecords + 2, (u16) data->contentCount);
    mbedtls_sha256_ret(chunks, data->contentCount * TMD_CHUNK_SIZE, infoRecords + 4, 0);
    mbedtls_sha256_ret(infoRecords, 0x900, header + 0xA4, 0);
}

static Result action_export_cia_write_tmd(export_cia_data* data) {
    u8* tmd = (u8*) calloc(1, data->tmdSize);
    if(tmd == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    action_export_cia_build_tmd(data, tmd);
    Result res = action_export_cia_write(data, data->tmdOffset, tmd, data->tmdSize);
    free(tmd);
    return res;
}

// The SMDH sits at 0x400 of the meta section; the rest of it stays zero.
static void action_export_cia_read_meta(export_cia_data* data, u8* meta) {
    static const u32 filePath[5] = {0x00000000, 0x00000000, 0x00000002, 0x6E6F6369, 0x00000000};
    u32 archivePath[4] = {(u32) data->title->titleId, (u32) (data->title->titleId >> 32), data->title->mediaType, 0};

    Handle fileHandle = 0;
    if(R_SUCCEEDED(FSUSER_OpenFileDirectly(&fileHandle, ARCHIVE_SAVEDATA_AND_CONTENT, fs_make_path_binary(archivePath, sizeof(archivePath)),
                                           fs_make_path_binary(filePath, sizeof(filePath)), FS_OPEN_READ, 0))) {
        u32 bytesRead = 0;
        FSFILE_Read(fileHandle, &bytesRead, 0, meta + 0x400, sizeof(SMDH));
        FSFILE_Close(fileHandle);
    }
}

static Result action_export_cia_write_meta(export_cia_data* data, u64 offset) {
    u8* meta = (u8*) calloc(1, CIA_META_SIZE);
    if(meta == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    action_export_cia_read_meta(data, meta);

    Result res = action_export_cia_write(data, offset, meta, CIA_META_SIZE);
    free(meta);
    return res;
}

// ---- preparing the file ----

static Result action_export_cia_list_contents(export_cia_data* data) {
    Result res = 0;

    u32 count = 0;
    if(R_SUCCEEDED(res = AM_GetNumExistingContentInfos(&count, data->title->titleId, data->title->mediaType))) {
        if(count == 0) {
            return R_APP_BAD_DATA;
        }

        data->contents = (AM_ContentInfo*) calloc(count, sizeof(AM_ContentInfo));
        data->hashes = calloc(count, 0x20);
        if(data->contents == NULL || data->hashes == NULL) {
            return R_APP_OUT_OF_MEMORY;
        }

        if(R_SUCCEEDED(res = AM_ListExistingContentInfos(&data->contentCount, data->contents, 0, count, data->title->titleId, data->title->mediaType))
           && data->contentCount == 0) {
            res = R_APP_BAD_DATA;
        }
    }

    return res;
}

static void action_export_cia_make_path(export_cia_data* data) {
    char base[0x80] = {'\0'};
    string_copy(base, data->title->hasMeta && !string_is_empty(data->title->meta.shortDescription) ? data->title->meta.shortDescription : data->title->productCode, sizeof(base));
    for(char* c = base; *c != '\0'; c++) {
        if(*c == '\n') {
            *c = ' ';
        }
    }

    char name[0x80] = {'\0'};
    string_escape_file_name(name, base, sizeof(name));

    snprintf(data->path, sizeof(data->path), APP_DATA_DIR "cias/%s [%016llX] v%u.cia", name, data->title->titleId, data->title->version);
}

// Makes the CIA file with everything but the contents and the TMD: header,
// certificates, ticket and meta. `meta` is the meta section when it is given
// (a title package carries it), else it is read from the title. The path is
// made from the title unless `data->path` is set already.
static Result action_export_cia_create_file(export_cia_data* data, const u8* meta) {
    Result res = 0;

    u8* head = (u8*) calloc(1, CIA_HEADER_SIZE);
    u8* certs = (u8*) calloc(1, CIA_CERT_SIZE);
    u8* ticket = (u8*) calloc(1, CIA_TICKET_SIZE);
    if(head == NULL || certs == NULL || ticket == NULL) {
        res = R_APP_OUT_OF_MEMORY;
    } else if(R_SUCCEEDED(res = action_export_cia_read_certs(certs))) {
        u64 contentSize = 0;
        for(u32 i = 0; i < data->contentCount; i++) {
            AM_ContentInfo* content = &data->contents[i];
            contentSize += content->size;
            head[0x20 + content->index / 8] |= (u8) (0x80 >> (content->index % 8));
        }

        bool hasMeta = action_export_cia_has_meta(data);

        data->tmdSize = TMD_HEADER_SIZE + data->contentCount * TMD_CHUNK_SIZE;
        u64 certOffset = CIA_ALIGN(CIA_HEADER_SIZE);
        u64 ticketOffset = CIA_ALIGN(certOffset + CIA_CERT_SIZE);
        data->tmdOffset = CIA_ALIGN(ticketOffset + CIA_TICKET_SIZE);
        data->contentsOffset = CIA_ALIGN(data->tmdOffset + data->tmdSize);
        u64 metaOffset = CIA_ALIGN(data->contentsOffset + contentSize);
        u64 totalSize = hasMeta ? metaOffset + CIA_META_SIZE : data->contentsOffset + contentSize;

        u32 headerSize = CIA_HEADER_SIZE, certSize = CIA_CERT_SIZE, ticketSize = CIA_TICKET_SIZE, metaSize = hasMeta ? CIA_META_SIZE : 0;
        memcpy(head + 0x00, &headerSize, 4);
        memcpy(head + 0x08, &certSize, 4);
        memcpy(head + 0x0C, &ticketSize, 4);
        memcpy(head + 0x10, &data->tmdSize, 4);
        memcpy(head + 0x14, &metaSize, 4);
        memcpy(head + 0x18, &contentSize, 8);

        action_export_cia_make_ticket(data, ticket);
        bool ownPath = data->path[0] == '\0';
        if(ownPath) {
            action_export_cia_make_path(data);
        }

        FS_Archive sdmcArchive = 0;
        if(R_SUCCEEDED(res = FSUSER_OpenArchive(&sdmcArchive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
            if(!ownPath || (R_SUCCEEDED(res = fs_ensure_dir(sdmcArchive, APP_DATA_DIR)) && R_SUCCEEDED(res = fs_ensure_dir(sdmcArchive, APP_DATA_DIR "cias/")))) {
                FS_Path* fsPath = fs_make_path_utf8(data->path);
                if(fsPath != NULL) {
                    if(!data->sinkResume) {
                        FSUSER_DeleteFile(sdmcArchive, *fsPath);
                    }

                    if(R_SUCCEEDED(res = FSUSER_OpenFile(&data->ciaHandle, sdmcArchive, *fsPath, FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) {
                        // The whole size first: a full SD card fails here, not at the end.
                        if(R_FAILED(res = FSFILE_SetSize(data->ciaHandle, totalSize))
                           || R_FAILED(res = action_export_cia_write(data, 0, head, CIA_HEADER_SIZE))
                           || R_FAILED(res = action_export_cia_write(data, certOffset, certs, CIA_CERT_SIZE))
                           || R_FAILED(res = action_export_cia_write(data, ticketOffset, ticket, CIA_TICKET_SIZE))
                           || (hasMeta && R_FAILED(res = meta != NULL ? action_export_cia_write(data, metaOffset, meta, CIA_META_SIZE) : action_export_cia_write_meta(data, metaOffset)))
                           || R_FAILED(res = action_export_cia_zero(data, CIA_HEADER_SIZE, certOffset))
                           || R_FAILED(res = action_export_cia_zero(data, certOffset + CIA_CERT_SIZE, ticketOffset))
                           || R_FAILED(res = action_export_cia_zero(data, ticketOffset + CIA_TICKET_SIZE, data->tmdOffset))
                           || R_FAILED(res = action_export_cia_zero(data, data->tmdOffset + data->tmdSize, data->contentsOffset))
                           || (hasMeta && R_FAILED(res = action_export_cia_zero(data, data->contentsOffset + contentSize, metaOffset)))) {
                            FSFILE_Close(data->ciaHandle);
                            data->ciaHandle = 0;
                            FSUSER_DeleteFile(sdmcArchive, *fsPath);
                        }
                    }

                    fs_free_path_utf8(fsPath);
                } else {
                    res = R_APP_OUT_OF_MEMORY;
                }
            }

            FSUSER_CloseArchive(sdmcArchive);
        }
    }

    free(head);
    free(certs);
    free(ticket);
    return res;
}

static Result action_export_cia_prepare(export_cia_data* data) {
    Result res = 0;

    if(action_export_cia_twl(data)) {
        return R_FAILED(res = action_export_cia_twl_prepare(data)) ? res : action_export_cia_create_file(data, NULL);
    }

    // Only Luma3DS has the call (an unknown SVC would kill the app).
    s64 luma = 0;
    if(R_FAILED(svcGetSystemInfo(&luma, 0x10000, 0)) || ((luma >> 8) & 0xFFFFFF) == 0) {
        return R_APP_NOT_IMPLEMENTED;
    }

    if(R_FAILED(res = action_export_cia_control_service(0, &data->pxiHandle, "PxiFS0"))) {
        data->pxiHandle = 0;
        return res;
    }

    if(R_FAILED(res = action_export_cia_list_contents(data)) || R_FAILED(res = action_export_cia_save_size(data))) {
        return res;
    }

    u32 archivePath[4] = {(u32) data->title->titleId, (u32) (data->title->titleId >> 32), data->title->mediaType, 0};
    if(R_FAILED(res = FSPXI_OpenArchive(data->pxiHandle, &data->pxiArchive, ARCHIVE_TITLE_ACCESS, fs_make_path_binary(archivePath, sizeof(archivePath))))) {
        return res;
    }

    data->pxiArchiveOpen = true;

    return action_export_cia_create_file(data, NULL);
}

static void action_export_cia_free(export_cia_data* data) {
    if(data->ciaHandle != 0) {
        FSFILE_Close(data->ciaHandle);
    }

    if(data->pxiArchiveOpen) {
        FSPXI_CloseArchive(data->pxiHandle, data->pxiArchive);
    }

    if(data->pxiHandle != 0) {
        svcCloseHandle(data->pxiHandle);
    }

    if(data->twlFile != 0) {
        FSFILE_Close(data->twlFile);
    }

    if(data->twlArchive != 0) {
        fs_close_archive(data->twlArchive);
    }

    free(data->contents);
    free(data->hashes);
    free(data->jobBuffer);
    free(data->streamHeader);
    free(data->sinkHeader);
    free(data->orderedHead);
    free(data->orderedTail);
    free(data);
}

static void action_export_cia_delete_file(export_cia_data* data) {
    FS_Path* fsPath = fs_make_path_utf8(data->path);
    if(fsPath != NULL) {
        FS_Archive sdmcArchive = 0;
        if(R_SUCCEEDED(FSUSER_OpenArchive(&sdmcArchive, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, "")))) {
            FSUSER_DeleteFile(sdmcArchive, *fsPath);
            FSUSER_CloseArchive(sdmcArchive);
        }

        fs_free_path_utf8(fsPath);
    }
}

// ---- copying the contents ----

static void action_export_cia_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    task_draw_title_info(view, ((export_cia_data*) data)->title, x1, y1, x2, y2);
}

static Result action_export_cia_is_src_directory(void* data, u32 index, bool* isDirectory) {
    *isDirectory = false;
    return 0;
}

static Result action_export_cia_make_dst_directory(void* data, u32 index) {
    return 0;
}

static Result action_export_cia_open_src(void* data, u32 index, u32* handle) {
    export_cia_data* exportData = (export_cia_data*) data;

    // A retry starts over from the first content.
    if(index == 0) {
        exportData->contentOffset = 0;
    }

    // Raw content access by TMD index. Handles are the index plus one: the data
    // operation takes 0 as no handle and would skip closing it.
    *handle = index + 1;
    if(exportData->twlArchive != 0) {
        return action_export_cia_twl_open(exportData, index, &exportData->twlFile);
    }

    u32 filePath[5] = {2, exportData->contents[index].index, 0, 0, 0};
    return FSPXI_OpenFile(exportData->pxiHandle, &exportData->pxiFile, exportData->pxiArchive, fs_make_path_binary(filePath, sizeof(filePath)), FS_OPEN_READ, 0);
}

static Result action_export_cia_close_src(void* data, u32 index, bool succeeded, u32 handle) {
    export_cia_data* exportData = (export_cia_data*) data;
    if(exportData->twlArchive != 0) {
        Result res = FSFILE_Close(exportData->twlFile);
        exportData->twlFile = 0;
        return res;
    }

    return FSPXI_CloseFile(exportData->pxiHandle, exportData->pxiFile);
}

static Result action_export_cia_get_src_size(void* data, u32 handle, u64* size) {
    export_cia_data* exportData = (export_cia_data*) data;

    Result res = exportData->twlArchive != 0 ? FSFILE_GetSize(exportData->twlFile, size)
                                             : FSPXI_GetFileSize(exportData->pxiHandle, exportData->pxiFile, size);
    if(R_SUCCEEDED(res) && *size != exportData->contents[handle - 1].size) {
        res = R_APP_BAD_DATA;
    }

    return res;
}

static Result action_export_cia_read_src(void* data, u32 handle, u32* bytesRead, void* buffer, u64 offset, u32 size) {
    export_cia_data* exportData = (export_cia_data*) data;
    if(selftest_fault("export.read")) {
        return R_APP_IO_ERROR;
    }

    if(exportData->twlArchive != 0) {
        return FSFILE_Read(exportData->twlFile, bytesRead, offset, buffer, size);
    }

    return FSPXI_ReadFile(exportData->pxiHandle, exportData->pxiFile, bytesRead, offset, buffer, size);
}

// The copy runs on the system core, which only gets 30% of its time: reading,
// hashing and writing one after another there crawled. Each block read is
// handed over to two threads, one writing it (I/O, system core) and one hashing
// it (core 2 on a New 3DS, else the app core), while the next block is read.
static void action_export_cia_write_thread(void* arg) {
    export_cia_data* exportData = (export_cia_data*) arg;

    u32 bytesWritten = 0;
    exportData->writeResult = FSFILE_Write(exportData->ciaHandle, &bytesWritten, exportData->jobOffset, exportData->jobBuffer, exportData->jobSize, 0);
    if(R_SUCCEEDED(exportData->writeResult) && bytesWritten != exportData->jobSize) {
        exportData->writeResult = R_APP_IO_ERROR;
    }
}

static void action_export_cia_hash_thread(void* arg) {
    export_cia_data* exportData = (export_cia_data*) arg;
    mbedtls_sha256_update_ret(&exportData->sha, exportData->jobBuffer, exportData->jobSize);
}

// Waits for the block in flight; its write result.
static Result action_export_cia_wait_job(export_cia_data* exportData) {
    if(exportData->writer != NULL) {
        threadJoin(exportData->writer, U64_MAX);
        threadFree(exportData->writer);
        exportData->writer = NULL;
    }

    if(exportData->hasher != NULL) {
        threadJoin(exportData->hasher, U64_MAX);
        threadFree(exportData->hasher);
        exportData->hasher = NULL;
    }

    Result res = exportData->writeResult;
    exportData->writeResult = 0;
    return res;
}

static Result action_export_cia_open_dst(void* data, u32 index, void* initialReadBlock, u64 size, u32* handle) {
    export_cia_data* exportData = (export_cia_data*) data;

    if(exportData->jobBuffer == NULL && (exportData->jobBuffer = (u8*) malloc(exportData->exportInfo.bufferSize)) == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    mbedtls_sha256_init(&exportData->sha);
    mbedtls_sha256_starts_ret(&exportData->sha, 0);

    *handle = index + 1;
    return 0;
}

static Result action_export_cia_close_dst(void* data, u32 index, bool succeeded, u32 handle) {
    export_cia_data* exportData = (export_cia_data*) data;

    Result res = action_export_cia_wait_job(exportData);

    mbedtls_sha256_finish_ret(&exportData->sha, exportData->hashes[index]);
    mbedtls_sha256_free(&exportData->sha);

    if(!succeeded || R_FAILED(res)) {
        return res;
    }

    exportData->contentOffset += exportData->contents[index].size;

    // The TMD goes in once every content's hash is known.
    return index == exportData->contentCount - 1 ? action_export_cia_write_tmd(exportData) : 0;
}

static Result action_export_cia_write_dst(void* data, u32 handle, u32* bytesWritten, void* buffer, u64 offset, u32 size) {
    export_cia_data* exportData = (export_cia_data*) data;

    Result res = action_export_cia_wait_job(exportData);
    if(R_FAILED(res)) {
        return res;
    }

    if(selftest_fault("export.write")) {
        return R_APP_IO_ERROR;
    }

    memcpy(exportData->jobBuffer, buffer, size);
    exportData->jobSize = size;
    exportData->jobOffset = exportData->contentsOffset + exportData->contentOffset + offset;

    exportData->writer = threadCreate(action_export_cia_write_thread, exportData, 0x4000, 0x18, 1, false);
    exportData->hasher = threadCreate(action_export_cia_hash_thread, exportData, 0x4000, 0x31, 2, false);
    if(exportData->hasher == NULL) {
        exportData->hasher = threadCreate(action_export_cia_hash_thread, exportData, 0x4000, 0x31, 0, false);
    }

    if(exportData->writer == NULL || exportData->hasher == NULL) {
        action_export_cia_wait_job(exportData);
        return R_APP_THREAD_CREATE_FAILED;
    }

    *bytesWritten = size;
    return 0;
}

// Several titles exported one after another (Titles' marked ones): copies of their title_info, owned here.
static struct {
    title_info* titles;
    u32 count;
    u32 next;        // The one to start after the current one.
    u32 ok;
    Result lastError;
} export_batch;

static void action_export_cia_batch_next();

static bool action_export_cia_error(void* data, u32 index, Result res, ui_view** errorView) {
    // In a batch the failure is said in the summary: nobody has to answer for the others to go on.
    if(export_batch.titles != NULL) {
        export_batch.lastError = res;
        *errorView = NULL;
        return false;
    }

    *errorView = error_display_res(((export_cia_data*) data)->title, task_draw_title_info, res, "Failed to export CIA.");
    // Never skip a content: the file would be broken.
    return false;
}

static void action_export_cia_update(ui_view* view, void* data, float* progress, char* text) {
    export_cia_data* exportData = (export_cia_data*) data;

    if(info_task_finished(view, &exportData->exportInfo.finished, exportData->exportInfo.cancelEvent)) {
        FSFILE_Close(exportData->ciaHandle);
        exportData->ciaHandle = 0;

        bool ok = R_SUCCEEDED(exportData->exportInfo.result);
        if(!ok) {
            action_export_cia_delete_file(exportData);
        }

        if(export_batch.titles != NULL) {
            // The next of the batch, or its summary. A cancel (B) stops the batch.
            if(ok) {
                export_batch.ok++;
            } else if(exportData->exportInfo.result == R_APP_CANCELLED) {
                export_batch.next = export_batch.count;
            } else if(R_SUCCEEDED(export_batch.lastError)) {
                export_batch.lastError = exportData->exportInfo.result;
            }

            action_export_cia_free(exportData);
            action_export_cia_batch_next();
            return;
        }

        if(ok) {
            prompt_display_notify("Success", "CIA exported to /nsa/cias/.", COLOR_TEXT, exportData->title, task_draw_title_info, NULL);
        }

        action_export_cia_free(exportData);

        return;
    }

    *progress = exportData->exportInfo.currTotal != 0 ? (float) ((double) exportData->exportInfo.currProcessed / (double) exportData->exportInfo.currTotal) : 0;
    snprintf(text, PROGRESS_TEXT_MAX, _("%lu / %lu\n%.2f %s / %.2f %s\n%.2f %s/s"),
             exportData->exportInfo.processed + 1 > exportData->exportInfo.total ? exportData->exportInfo.total : exportData->exportInfo.processed + 1,
             exportData->exportInfo.total,
             ui_get_display_size(exportData->exportInfo.currProcessed),
             ui_get_display_size_units(exportData->exportInfo.currProcessed),
             ui_get_display_size(exportData->exportInfo.currTotal),
             ui_get_display_size_units(exportData->exportInfo.currTotal),
             ui_get_display_size(exportData->exportInfo.bytesPerSecond),
             ui_get_display_size_units(exportData->exportInfo.bytesPerSecond));
}

static void action_export_cia_onresponse(ui_view* view, void* data, u32 response) {
    export_cia_data* exportData = (export_cia_data*) data;

    if(response != PROMPT_YES) {
        action_export_cia_free(exportData);
        return;
    }

    Result res = action_export_cia_prepare(exportData);
    if(R_FAILED(res) && export_batch.titles != NULL) {
        // A title of a batch that can not be read: noted, and the next one.
        export_batch.lastError = res;
        action_export_cia_free(exportData);
        if(res == R_APP_NOT_IMPLEMENTED) {
            export_batch.next = export_batch.count;   // No Luma3DS: none of them can be.
        }

        action_export_cia_batch_next();
        return;
    }

    if(R_FAILED(res)) {
        if(res == R_APP_NOT_IMPLEMENTED) {
            error_display(exportData->title, task_draw_title_info, "Exporting a CIA needs Luma3DS.");
        } else {
            error_display_res(exportData->title, task_draw_title_info, res, "Failed to prepare the CIA.");
        }

        action_export_cia_free(exportData);
        return;
    }

    exportData->exportInfo.total = exportData->contentCount;
    if(R_SUCCEEDED(res = task_data_op(&exportData->exportInfo))) {
        info_display("Exporting CIA", "Press B to cancel.", true, data, action_export_cia_update, action_export_cia_draw_top);
    } else {
        if(export_batch.titles == NULL) {
            error_display_res(exportData->title, task_draw_title_info, res, "Failed to initiate CIA export.");
        } else {
            export_batch.lastError = res;
        }

        FSFILE_Close(exportData->ciaHandle);
        exportData->ciaHandle = 0;
        action_export_cia_delete_file(exportData);
        action_export_cia_free(exportData);
        if(export_batch.titles != NULL) {
            action_export_cia_batch_next();
        }
    }
}

// A title's export, set up and not started.
static export_cia_data* action_export_cia_new(title_info* title) {
    export_cia_data* data = (export_cia_data*) calloc(1, sizeof(export_cia_data));
    if(data == NULL) {
        return NULL;
    }

    data->title = title;

    data->exportInfo.data = data;

    data->exportInfo.op = DATAOP_COPY;

    data->exportInfo.bufferSize = 1024 * 1024;
    data->exportInfo.copyEmpty = false;

    data->exportInfo.isSrcDirectory = action_export_cia_is_src_directory;
    data->exportInfo.makeDstDirectory = action_export_cia_make_dst_directory;

    data->exportInfo.openSrc = action_export_cia_open_src;
    data->exportInfo.closeSrc = action_export_cia_close_src;
    data->exportInfo.getSrcSize = action_export_cia_get_src_size;
    data->exportInfo.readSrc = action_export_cia_read_src;

    data->exportInfo.openDst = action_export_cia_open_dst;
    data->exportInfo.closeDst = action_export_cia_close_dst;
    data->exportInfo.writeDst = action_export_cia_write_dst;

    data->exportInfo.error = action_export_cia_error;

    data->exportInfo.finished = true;
    return data;
}

void action_export_cia(linked_list* items, list_item* selected) {
    export_cia_data* data = action_export_cia_new((title_info*) selected->data);
    if(data == NULL) {
        error_display(NULL, NULL, "Failed to allocate export CIA data.");
        return;
    }

    prompt_display_yes_no("Confirmation", "Export the selected title as a CIA?", COLOR_TEXT, data, action_export_cia_draw_top, action_export_cia_onresponse);
}

// ---- several titles, one after another ----

static void action_export_cia_batch_next() {
    while(export_batch.next < export_batch.count) {
        export_cia_data* data = action_export_cia_new(&export_batch.titles[export_batch.next++]);
        if(data == NULL) {
            export_batch.lastError = R_APP_OUT_OF_MEMORY;
            continue;
        }

        action_export_cia_onresponse(NULL, data, PROMPT_YES);
        return;
    }

    // All tried: what went, and why the others did not.
    char text[256];
    u32 count = export_batch.count;
    u32 ok = export_batch.ok;
    if(ok == count) {
        snprintf(text, sizeof(text), ok == 1 ? _("CIA exported to /nsa/cias/.") : _("Exported %lu titles to /nsa/cias/."), (unsigned long) ok);
    } else if(export_batch.lastError == R_APP_NOT_IMPLEMENTED) {
        snprintf(text, sizeof(text), "%s", _("Exporting a CIA needs Luma3DS."));
    } else {
        snprintf(text, sizeof(text), _("Exported %lu of %lu titles to /nsa/cias/."), (unsigned long) ok, (unsigned long) count);
        if(R_FAILED(export_batch.lastError)) {
            size_t used = strlen(text);
            snprintf(text + used, sizeof(text) - used, " (%08lX)", export_batch.lastError);
        }
    }

    free(export_batch.titles);
    memset(&export_batch, 0, sizeof(export_batch));

    led_blink(ok == count);
    prompt_display_notify(ok == count ? "Success" : "Failure", text, COLOR_TEXT, NULL, NULL, NULL);
}

static void action_export_cias_onresponse(ui_view* view, void* data, u32 response) {
    if(response != PROMPT_YES) {
        free(export_batch.titles);
        memset(&export_batch, 0, sizeof(export_batch));
        return;
    }

    action_export_cia_batch_next();
}

void action_export_cias(title_info* titles, u32 count) {
    if(export_batch.titles != NULL || count == 0) {
        free(titles);
        return;
    }

    export_batch.titles = titles;
    export_batch.count = count;
    export_batch.next = 0;
    export_batch.ok = 0;
    export_batch.lastError = 0;

    char text[160];
    if(count == 1) {
        snprintf(text, sizeof(text), "%s", _("Export the marked title as a CIA to /nsa/cias/?"));
    } else {
        snprintf(text, sizeof(text), _("Export the %lu marked titles as CIAs to /nsa/cias/?"), (unsigned long) count);
    }
    prompt_display_yes_no("Confirmation", text, COLOR_TEXT, NULL, NULL, action_export_cias_onresponse);
}

// A DSiWare title goes as its CIA, made while it is sent (action_export_cia_ordered_read), and not as a title package:
// a package only says one save size, so a console with an older NSA would build a wrong TMD from it. For the receiver it
// is a file like any other. Its contents (16 MB at most) are read once before, for the TMD's hashes.
typedef struct {
    export_cia_data* stream;
    char name[FILE_NAME_MAX];

    Thread thread;
    u64 total;
    volatile u64 done;
    volatile bool cancel;
    volatile bool finished;
    Result result;
} export_cia_twl_send;

static void action_export_cia_twl_send_thread(void* arg) {
    export_cia_twl_send* send = (export_cia_twl_send*) arg;
    send->result = action_export_cia_ordered_hash(send->stream, &send->done, &send->cancel);
    send->finished = true;
}

static void action_export_cia_twl_send_draw_top(ui_view* view, void* data, float x1, float y1, float x2, float y2) {
    task_draw_title_info(view, ((export_cia_twl_send*) data)->stream->title, x1, y1, x2, y2);
}

static void action_export_cia_twl_send_update(ui_view* view, void* data, float* progress, char* text) {
    export_cia_twl_send* send = (export_cia_twl_send*) data;
    if(!send->finished) {
        if(hidKeysDown() & KEY_B) {
            send->cancel = true;
        }

        *progress = send->total != 0 ? (float) ((double) send->done / (double) send->total) : 0;
        snprintf(text, PROGRESS_TEXT_MAX, "%s", _("Reading the title..."));
        return;
    }

    threadJoin(send->thread, U64_MAX);
    threadFree(send->thread);

    ui_pop();
    info_destroy(view);

    title_info* title = send->stream->title;
    u64 size = 0;
    Result res = send->result;
    if(R_SUCCEEDED(res)) {
        res = action_export_cia_ordered_make(send->stream, &size);
    }

    if(R_SUCCEEDED(res)) {
        transfer_send_stream(send->stream, send->name, size);
    } else {
        action_export_cia_free(send->stream);
        if(res != R_APP_CANCELLED) {
            error_display_res(title, task_draw_title_info, res, "Could not read the title.");
        }
    }

    free(send);
}

static void action_export_cia_twl_send_start(export_cia_data* stream, const char* name) {
    export_cia_twl_send* send = (export_cia_twl_send*) calloc(1, sizeof(export_cia_twl_send));
    if(send != NULL) {
        send->stream = stream;
        string_copy(send->name, name, sizeof(send->name));
        for(u32 i = 0; i < stream->contentCount; i++) {
            send->total += stream->contents[i].size;
        }

        send->thread = threadCreate(action_export_cia_twl_send_thread, send, 0x8000, 0x30, -2, false);
    }

    if(send == NULL || send->thread == NULL) {
        free(send);
        action_export_cia_free(stream);
        error_display(NULL, NULL, "Failed to allocate transfer data.");
        return;
    }

    info_display("Sending", "\uE001 cancel", true, send, action_export_cia_twl_send_update, action_export_cia_twl_send_draw_top);
}

// Sends the title to another 3DS as a title package, with no CIA made first.
void action_export_cia_send(linked_list* items, list_item* selected) {
    title_info* title = (title_info*) selected->data;

    export_cia_data* stream = NULL;
    u64 streamSize = 0;
    char name[FILE_NAME_MAX];

    Result res = action_export_cia_stream_open(title, &stream, &streamSize, name, sizeof(name));
    if(R_FAILED(res)) {
        if(res == R_APP_NOT_IMPLEMENTED) {
            error_display(title, task_draw_title_info, "Exporting a CIA needs Luma3DS.");
        } else {
            error_display_res(title, task_draw_title_info, res, "Failed to prepare the CIA.");
        }

        return;
    }

    if(action_export_cia_twl(stream)) {
        action_export_cia_twl_send_start(stream, name);
        return;
    }

    transfer_send_stream(stream, name, streamSize);
}

// ---- title packages ----
//
// To send a title to another console without making a CIA first, the contents
// go over the network as they are read, and the other console builds the CIA
// while they arrive (it can go back and write the TMD, which a stream cannot).
// The stream is:
//   "NSAP", format 1, title ID (8), version (4), save size (4), has meta (4),
//   content count n (4)                        all big endian, 32 bytes
//   n x { content ID (4), index (2), type (2), size (8) }
//   the meta section (CIA_META_SIZE bytes), if has meta
//   every content as it is, in that order.

#define PACKAGE_MAGIC "NSAP"
#define PACKAGE_HEAD_SIZE 32
#define PACKAGE_ENTRY_SIZE 16
#define PACKAGE_CONTENTS_MAX 1024

static u32 action_export_cia_get32(const u8* p) {
    return (u32) p[0] << 24 | (u32) p[1] << 16 | (u32) p[2] << 8 | p[3];
}

static u16 action_export_cia_get16(const u8* p) {
    return (u16) ((u16) p[0] << 8 | p[1]);
}

static u64 action_export_cia_get64(const u8* p) {
    return (u64) action_export_cia_get32(p) << 32 | action_export_cia_get32(p + 4);
}

static void action_export_cia_stream_make_header(export_cia_data* data) {
    u32 count = data->contentCount;
    bool hasMeta = action_export_cia_has_meta(data);

    u8* header = data->streamHeader;
    memcpy(header, PACKAGE_MAGIC, 4);
    action_export_cia_put32(header + 4, 1);
    action_export_cia_put64(header + 8, data->title->titleId);
    action_export_cia_put32(header + 16, data->title->version);
    action_export_cia_put32(header + 20, data->saveSize);
    action_export_cia_put32(header + 24, hasMeta ? 1 : 0);
    action_export_cia_put32(header + 28, count);

    for(u32 i = 0; i < count; i++) {
        u8* entry = header + PACKAGE_HEAD_SIZE + i * PACKAGE_ENTRY_SIZE;
        action_export_cia_put32(entry, data->contents[i].contentId);
        action_export_cia_put16(entry + 4, data->contents[i].index);
        action_export_cia_put16(entry + 6, data->contents[i].type);
        action_export_cia_put64(entry + 8, data->contents[i].size);
    }

    if(hasMeta) {
        action_export_cia_read_meta(data, header + PACKAGE_HEAD_SIZE + count * PACKAGE_ENTRY_SIZE);
    }
}

// Opens `title` for sending: its size as a package (`streamSize`) and the name
// its CIA should have. Nothing goes out yet.
Result action_export_cia_stream_open(title_info* title, export_cia_data** out, u64* streamSize, char* name, size_t nameSize) {
    // Only Luma3DS has the call (an unknown SVC would kill the app).
    s64 luma = 0;
    if(!action_export_cia_is_dsiware(title->titleId) && (R_FAILED(svcGetSystemInfo(&luma, 0x10000, 0)) || ((luma >> 8) & 0xFFFFFF) == 0)) {
        return R_APP_NOT_IMPLEMENTED;
    }

    export_cia_data* data = (export_cia_data*) calloc(1, sizeof(export_cia_data));
    if(data == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    data->title = title;
    data->streaming = true;
    LightLock_Init(&data->pxiLock);

    Result res = 0;
    if(action_export_cia_twl(data)) {
        if(R_SUCCEEDED(res = action_export_cia_twl_prepare(data))) {
            data->streamHeaderSize = PACKAGE_HEAD_SIZE + data->contentCount * PACKAGE_ENTRY_SIZE;
            if((data->streamHeader = (u8*) calloc(1, data->streamHeaderSize)) == NULL) {
                res = R_APP_OUT_OF_MEMORY;
            }
        }
    } else if(R_FAILED(res = action_export_cia_control_service(0, &data->pxiHandle, "PxiFS0"))) {
        data->pxiHandle = 0;
    } else if(R_SUCCEEDED(res = action_export_cia_list_contents(data))) {
        u32 archivePath[4] = {(u32) title->titleId, (u32) (title->titleId >> 32), title->mediaType, 0};
        if(R_SUCCEEDED(res = FSPXI_OpenArchive(data->pxiHandle, &data->pxiArchive, ARCHIVE_TITLE_ACCESS, fs_make_path_binary(archivePath, sizeof(archivePath))))) {
            data->pxiArchiveOpen = true;

            data->streamHeaderSize = PACKAGE_HEAD_SIZE + data->contentCount * PACKAGE_ENTRY_SIZE + (title->hasMeta ? CIA_META_SIZE : 0);
            if(R_SUCCEEDED(res = action_export_cia_save_size(data)) && (data->streamHeader = (u8*) calloc(1, data->streamHeaderSize)) == NULL) {
                res = R_APP_OUT_OF_MEMORY;
            }
        }
    }

    if(R_FAILED(res)) {
        action_export_cia_free(data);
        return res;
    }

    action_export_cia_stream_make_header(data);

    u64 total = data->streamHeaderSize;
    for(u32 i = 0; i < data->contentCount; i++) {
        total += data->contents[i].size;
    }

    action_export_cia_make_path(data);
    const char* base = strrchr(data->path, '/');
    string_copy(name, base != NULL ? base + 1 : data->path, nameSize);

    *streamSize = total;
    *out = data;
    return 0;
}

// What the sender needs to cut the package in chunks and read them: the header
// (kept in memory) and each content.
const u8* action_export_cia_stream_header(export_cia_data* data, u32* size) {
    *size = data->streamHeaderSize;
    return data->streamHeader;
}

u32 action_export_cia_stream_content_count(export_cia_data* data) {
    return data->contentCount;
}

u64 action_export_cia_stream_content_size(export_cia_data* data, u32 index) {
    return data->contents[index].size;
}

// Reads from content `index` (by its place in the list). Safe from several threads.
Result action_export_cia_stream_read(export_cia_data* data, u32 index, u64 offset, void* buffer, u32 size) {
    if(selftest_fault("title.read")) {
        return R_APP_IO_ERROR;
    }

    if(data->twlArchive != 0) {
        Handle twlFile = 0;
        Result twlRes = action_export_cia_twl_open(data, index, &twlFile);
        if(R_SUCCEEDED(twlRes)) {
            u32 twlRead = 0;
            twlRes = FSFILE_Read(twlFile, &twlRead, offset, buffer, size);
            if(R_SUCCEEDED(twlRes) && twlRead != size) {
                twlRes = R_APP_IO_ERROR;
            }

            FSFILE_Close(twlFile);
        }

        return twlRes;
    }

    u32 filePath[5] = {2, data->contents[index].index, 0, 0, 0};

    LightLock_Lock(&data->pxiLock);

    FSPXI_File file = 0;
    Result res = FSPXI_OpenFile(data->pxiHandle, &file, data->pxiArchive, fs_make_path_binary(filePath, sizeof(filePath)), FS_OPEN_READ, 0);
    if(R_SUCCEEDED(res)) {
        u32 bytesRead = 0;
        res = FSPXI_ReadFile(data->pxiHandle, file, &bytesRead, offset, buffer, size);
        if(R_SUCCEEDED(res) && bytesRead != size) {
            res = R_APP_IO_ERROR;
        }

        FSPXI_CloseFile(data->pxiHandle, file);
    }

    LightLock_Unlock(&data->pxiLock);

    return res;
}

void action_export_cia_stream_free(export_cia_data* data) {
    action_export_cia_free(data);
}

// ---- a CIA in order (issue #53) ----
//
// For a receiver that installs the title while it arrives, with no room for its CIA: AM takes a CIA from its start, so
// the TMD, which holds every content's hash, comes before the contents. They are read once first to hash them; then the
// CIA is `head` (header, certificates, ticket, TMD, up to the contents), each content as it is, and `tail` (up to the
// meta, and the meta).

#define ORDERED_BLOCK (256 * 1024)

Result action_export_cia_ordered_hash(export_cia_data* data, volatile u64* done, volatile bool* cancel) {
    u8* buffer = (u8*) malloc(ORDERED_BLOCK);
    if(buffer == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    Result res = 0;
    for(u32 i = 0; i < data->contentCount && R_SUCCEEDED(res); i++) {
        mbedtls_sha256_context sha;
        mbedtls_sha256_init(&sha);
        mbedtls_sha256_starts_ret(&sha, 0);

        u64 size = data->contents[i].size;
        for(u64 offset = 0; offset < size && R_SUCCEEDED(res); ) {
            if(cancel != NULL && *cancel) {
                res = R_APP_CANCELLED;
                break;
            }

            u32 want = size - offset > ORDERED_BLOCK ? ORDERED_BLOCK : (u32) (size - offset);
            if(R_SUCCEEDED(res = action_export_cia_stream_read(data, i, offset, buffer, want))) {
                mbedtls_sha256_update_ret(&sha, buffer, want);
                offset += want;
                if(done != NULL) {
                    *done += want;
                }
            }
        }

        if(R_SUCCEEDED(res)) {
            mbedtls_sha256_finish_ret(&sha, data->hashes[i]);
        }

        mbedtls_sha256_free(&sha);
    }

    free(buffer);
    return res;
}

Result action_export_cia_ordered_make(export_cia_data* data, u64* size) {
    u64 contentSize = 0;
    for(u32 i = 0; i < data->contentCount; i++) {
        contentSize += data->contents[i].size;
    }

    bool hasMeta = action_export_cia_has_meta(data);
    data->tmdSize = TMD_HEADER_SIZE + data->contentCount * TMD_CHUNK_SIZE;
    u64 certOffset = CIA_ALIGN(CIA_HEADER_SIZE);
    u64 ticketOffset = CIA_ALIGN(certOffset + CIA_CERT_SIZE);
    data->tmdOffset = CIA_ALIGN(ticketOffset + CIA_TICKET_SIZE);
    data->contentsOffset = CIA_ALIGN(data->tmdOffset + data->tmdSize);
    u64 metaOffset = CIA_ALIGN(data->contentsOffset + contentSize);

    free(data->orderedHead);
    free(data->orderedTail);
    data->orderedHeadSize = (u32) data->contentsOffset;
    data->orderedHead = (u8*) calloc(1, data->orderedHeadSize);
    data->orderedTailSize = hasMeta ? (u32) (metaOffset - (data->contentsOffset + contentSize)) + CIA_META_SIZE : 0;
    data->orderedTail = data->orderedTailSize > 0 ? (u8*) calloc(1, data->orderedTailSize) : NULL;
    if(data->orderedHead == NULL || (data->orderedTailSize > 0 && data->orderedTail == NULL)) {
        return R_APP_OUT_OF_MEMORY;
    }

    // As action_export_cia_create_file writes them.
    u8* head = data->orderedHead;
    for(u32 i = 0; i < data->contentCount; i++) {
        head[0x20 + data->contents[i].index / 8] |= (u8) (0x80 >> (data->contents[i].index % 8));
    }

    u32 headerSize = CIA_HEADER_SIZE, certSize = CIA_CERT_SIZE, ticketSize = CIA_TICKET_SIZE, metaSize = hasMeta ? CIA_META_SIZE : 0;
    memcpy(head + 0x00, &headerSize, 4);
    memcpy(head + 0x08, &certSize, 4);
    memcpy(head + 0x0C, &ticketSize, 4);
    memcpy(head + 0x10, &data->tmdSize, 4);
    memcpy(head + 0x14, &metaSize, 4);
    memcpy(head + 0x18, &contentSize, 8);

    action_export_cia_read_certs(head + certOffset);
    action_export_cia_make_ticket(data, head + ticketOffset);
    action_export_cia_build_tmd(data, head + data->tmdOffset);

    // The meta the package's header holds (read from the title when it was opened).
    if(hasMeta && data->streamHeader != NULL) {
        memcpy(data->orderedTail + data->orderedTailSize - CIA_META_SIZE, data->streamHeader + PACKAGE_HEAD_SIZE + data->contentCount * PACKAGE_ENTRY_SIZE, CIA_META_SIZE);
    }

    *size = data->orderedHeadSize + contentSize + data->orderedTailSize;
    return 0;
}

const u8* action_export_cia_ordered_head(export_cia_data* data, u32* size) {
    *size = data->orderedHead != NULL ? data->orderedHeadSize : 0;
    return data->orderedHead;
}

u32 action_export_cia_ordered_segments(export_cia_data* data, u64* segments) {
    u32 count = 0;
    segments[count++] = data->orderedHeadSize;
    for(u32 i = 0; i < data->contentCount; i++) {
        segments[count++] = data->contents[i].size;
    }

    if(data->orderedTailSize > 0) {
        segments[count++] = data->orderedTailSize;
    }

    return count;
}

Result action_export_cia_ordered_read(export_cia_data* data, u32 segment, u64 offset, void* buffer, u32 size) {
    if(segment == 0) {
        memcpy(buffer, data->orderedHead + offset, size);
        return 0;
    }

    if(segment <= data->contentCount) {
        return action_export_cia_stream_read(data, segment - 1, offset, buffer, size);
    }

    memcpy(buffer, data->orderedTail + offset, size);
    return 0;
}

// Receiving: a CIA is built at `path` from the package that is written to it.

Result action_export_cia_sink_open(const char* path, u64 size, bool resume, export_cia_data** out) {
    export_cia_data* data = (export_cia_data*) calloc(1, sizeof(export_cia_data));
    if(data == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    data->sink = true;
    data->sinkResume = resume;
    data->sinkSize = size;
    data->title = &data->sinkTitle;
    string_copy(data->path, path, sizeof(data->path));
    LightLock_Init(&data->sinkLock);

    *out = data;
    return 0;
}

// The package's header is complete: the title, its contents and the CIA's
// skeleton on the SD card.
static Result action_export_cia_sink_start(export_cia_data* data) {
    const u8* header = data->sinkHeader;
    u32 count = action_export_cia_get32(header + 28);

    data->sinkTitle.titleId = action_export_cia_get64(header + 8);
    data->sinkTitle.version = (u16) action_export_cia_get32(header + 16);
    data->sinkTitle.hasMeta = action_export_cia_get32(header + 24) != 0;
    data->saveSize = action_export_cia_get32(header + 20);
    data->saveSizeKnown = true;

    data->contentCount = count;
    data->contents = (AM_ContentInfo*) calloc(count, sizeof(AM_ContentInfo));
    data->hashes = calloc(count, 0x20);
    data->sinkStarts = (u64*) calloc(count, sizeof(u64));
    if(data->contents == NULL || data->hashes == NULL || data->sinkStarts == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    u64 position = data->sinkHeaderSize;
    for(u32 i = 0; i < count; i++) {
        const u8* entry = header + PACKAGE_HEAD_SIZE + i * PACKAGE_ENTRY_SIZE;
        data->contents[i].contentId = action_export_cia_get32(entry);
        data->contents[i].index = action_export_cia_get16(entry + 4);
        data->contents[i].type = action_export_cia_get16(entry + 6);
        data->contents[i].size = action_export_cia_get64(entry + 8);
        // No content is bigger than the SD card's FAT allows: the sums below
        // cannot overflow with that (at most PACKAGE_CONTENTS_MAX of them).
        if(data->contents[i].size > 0xFFFFFFFFULL) {
            return R_APP_BAD_DATA;
        }

        data->sinkStarts[i] = position;
        position += data->contents[i].size;
        data->sinkHashTotal += data->contents[i].size;
    }

    // The transfer ends when the hello's size has arrived: a header that says
    // otherwise would leave contents unwritten (or never end).
    if(position != data->sinkSize) {
        return R_APP_BAD_DATA;
    }

    const u8* meta = data->sinkTitle.hasMeta ? header + PACKAGE_HEAD_SIZE + count * PACKAGE_ENTRY_SIZE : NULL;
    return action_export_cia_create_file(data, meta);
}

// Bytes of the package at `offset`, in any order. The first piece is the header
// (offset 0, whole): everything else waits for it.
Result action_export_cia_sink_write_at(export_cia_data* data, u64 offset, const void* buffer, u32 size) {
    if(offset == 0 && !data->sinkReady) {
        const u8* in = (const u8*) buffer;

        if(size < PACKAGE_HEAD_SIZE || memcmp(in, PACKAGE_MAGIC, 4) != 0 || action_export_cia_get32(in + 4) != 1) {
            data->sinkFailed = true;
            return R_APP_BAD_DATA;
        }

        u32 count = action_export_cia_get32(in + 28);
        u32 full = PACKAGE_HEAD_SIZE + count * PACKAGE_ENTRY_SIZE + (action_export_cia_get32(in + 24) != 0 ? CIA_META_SIZE : 0);
        if(count == 0 || count > PACKAGE_CONTENTS_MAX || size != full) {
            data->sinkFailed = true;
            return R_APP_BAD_DATA;
        }

        data->sinkHeader = (u8*) malloc(full);
        if(data->sinkHeader == NULL) {
            data->sinkFailed = true;
            return R_APP_OUT_OF_MEMORY;
        }

        memcpy(data->sinkHeader, in, full);
        data->sinkHeaderSize = full;

        Result res = action_export_cia_sink_start(data);
        if(R_FAILED(res)) {
            data->sinkFailed = true;
            return res;
        }

        data->sinkReady = true;
        return 0;
    }

    u64 begin = osGetTime();
    while(!data->sinkReady) {
        if(data->sinkFailed || osGetTime() - begin > 60000) {
            return R_APP_BAD_DATA;
        }

        svcSleepThread(5000000);
    }

    // Which content does it belong to? A chunk never spans two.
    u32 content = 0;
    while(content + 1 < data->contentCount && data->sinkStarts[content + 1] <= offset) {
        content++;
    }

    u64 within = offset - data->sinkStarts[content];
    if(offset < data->sinkStarts[content] || within > data->contents[content].size || size > data->contents[content].size - within) {
        return R_APP_BAD_DATA;
    }

    LightLock_Lock(&data->sinkLock);
    Result res = action_export_cia_write(data, data->contentsOffset + (offset - data->sinkHeaderSize), buffer, size);
    LightLock_Unlock(&data->sinkLock);

    return res;
}

// How far the check of the written contents has got (it is the last step).
void action_export_cia_sink_progress(export_cia_data* data, u64* done, u64* total) {
    *done = data->sinkHashed;
    *total = data->sinkHashTotal;
}

// Everything has arrived: hashes the contents as they were written, and puts
// the TMD in.
Result action_export_cia_sink_finish(export_cia_data* data) {
    if(!data->sinkReady) {
        return R_APP_BAD_DATA;
    }

    u8* block = (u8*) malloc(256 * 1024);
    if(block == NULL) {
        return R_APP_OUT_OF_MEMORY;
    }

    Result res = 0;
    for(u32 i = 0; i < data->contentCount && R_SUCCEEDED(res); i++) {
        mbedtls_sha256_context sha;
        mbedtls_sha256_init(&sha);
        mbedtls_sha256_starts_ret(&sha, 0);

        u64 position = data->contentsOffset + (data->sinkStarts[i] - data->sinkHeaderSize);
        u64 left = data->contents[i].size;
        while(left > 0 && R_SUCCEEDED(res)) {
            u32 want = left < 256 * 1024 ? (u32) left : 256 * 1024;
            u32 bytesRead = 0;
            if(R_FAILED(res = FSFILE_Read(data->ciaHandle, &bytesRead, position, block, want)) || bytesRead != want) {
                if(R_SUCCEEDED(res)) {
                    res = R_APP_IO_ERROR;
                }

                break;
            }

            mbedtls_sha256_update_ret(&sha, block, want);
            position += want;
            left -= want;
            data->sinkHashed += want;
        }

        mbedtls_sha256_finish_ret(&sha, data->hashes[i]);
        mbedtls_sha256_free(&sha);
    }

    free(block);

    if(R_SUCCEEDED(res)) {
        res = action_export_cia_write_tmd(data);
    }

    data->sinkDone = R_SUCCEEDED(res);
    return res;
}

// Ends the CIA: on success when it is whole, else the file goes.
Result action_export_cia_sink_close(export_cia_data* data, bool succeeded, bool keepPartial) {
    Result res = 0;
    if(succeeded && !data->sinkDone) {
        res = R_APP_BAD_DATA;
    }

    if(data->ciaHandle != 0) {
        Result closeRes = FSFILE_Close(data->ciaHandle);
        data->ciaHandle = 0;
        if(R_SUCCEEDED(res)) {
            res = closeRes;
        }
    }

    if((R_FAILED(res) || !succeeded) && !(keepPartial && !succeeded)) {
        action_export_cia_delete_file(data);
    }

    free(data->sinkStarts);
    data->sinkStarts = NULL;
    action_export_cia_free(data);
    return res;
}
