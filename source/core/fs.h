#pragma once

#define FILE_NAME_MAX 256
#define FILE_PATH_MAX 512

typedef struct fs_filter_data_s {
    bool (*parentFilter)(void* data, const char* name, u32 attributes);
    void* parentFilterData;
} fs_filter_data;

bool fs_is_dir(FS_Archive archive, const char* path);
Result fs_ensure_dir(FS_Archive archive, const char* path);

// A long SD card operation (a big file made its whole size or deleted) on another thread: the card answers nothing
// else until it ends, so the main thread should not ask it anything that can wait (widget_storage keeps its last
// numbers), or the screen stands still. begin/end pair up; any number may overlap.
void fs_long_op(bool begin);
bool fs_long_op_running();

FS_Path fs_make_path_binary(const void* data, u32 size);
FS_Path* fs_make_path_utf8(const char* path);
void fs_free_path_utf8(FS_Path* path);
// Deletes a folder and all it holds. The path may end in '/': the console's FS refuses a folder that holds others
// ("not found") when it does, so it is dropped.
Result fs_delete_dir_recursively(FS_Archive archive, const char* path);

Result fs_open_archive(FS_Archive* archive, FS_ArchiveID id, FS_Path path);
Result fs_ref_archive(FS_Archive archive);
Result fs_close_archive(FS_Archive archive);

const char* fs_get_3dsx_path();
void fs_set_3dsx_path(const char* path);

int fs_make_3dsx_path(char* out, const char* name, size_t size);
int fs_make_smdh_path(char* out, const char* name, size_t size);

FS_MediaType fs_get_title_destination(u64 titleId);

// The content folder of a DSi title in ARCHIVE_NAND_TWL_FS ("/title/00030004/<low>/content/"), from the title ID that AM
// gives it: that memory keeps the DSi's own IDs, 00030004 for what AM calls 00048004.
void fs_make_twl_content_dir(char* out, u64 titleId, size_t size);

bool fs_filter_cias(void* data, const char* name, u32 attributes);
bool fs_filter_tickets(void* data, const char* name, u32 attributes);