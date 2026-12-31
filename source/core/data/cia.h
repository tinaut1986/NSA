#pragma once

typedef struct SMDH_s SMDH;

Result cia_get_title_id(u64* titleId, u8* cia, size_t size);
Result cia_get_title_version(u16* version, u8* cia, size_t size);
Result cia_file_get_smdh(SMDH* smdh, Handle handle);
// From a CIA's first bytes (`size` of them): the product code of its first content (empty when that content is encrypted
// or starts past them; `outSize` 17 or more), and where in the file its SMDH is (false when it carries none).
void cia_get_product_code(char* out, size_t outSize, const u8* cia, size_t size);
bool cia_get_smdh_offset(u64* offset, const u8* cia, size_t size);

// Whether a CIA's title needs a seed, told from its first content's NCCH header as the CIA goes by in pieces (an install
// writes it in order). Only a title whose header says so needs the seed from Nintendo's server; a CIA whose content is
// encrypted (its header unreadable) or that never showed the header is taken as maybe needing one, as FBI always did.
typedef struct {
    u64 content;     // Where the first content starts in the CIA (0: unknown).
    u8 magic[4];     // "NCCH", at content + 0x100.
    u8 flags7;       // NCCH flags[7], at content + 0x18F: 0x20 = uses a seed.
    u8 seen;         // Bytes of the above seen (5: all).
    u64 bytes;       // How much of the CIA went by, in order, and its CRC-32: for the install log (installlog.c).
    u32 crc;
} cia_seed_watch;

void cia_seed_watch_start(cia_seed_watch* watch, const u8* cia, size_t size);
void cia_seed_watch_feed(cia_seed_watch* watch, const void* buffer, u64 offset, u32 size);
bool cia_seed_watch_needed(const cia_seed_watch* watch);