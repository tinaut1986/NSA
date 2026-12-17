// What NSA's two hooks share (hook.c in the HID module, irhook.c in the IR module): the remapping table's layout,
// which application runs (Luma's pm:dbg) and reading a game's own table from the SD card, through the module's own
// srv session (`srv_get_handle`, the module's wrapper, given by its link script). Both were tried from inside HID on a
// 2DS (2026-11-28); the IR module has the same srv wrapper (0x102250).

typedef unsigned int u32;
typedef signed int s32;
typedef unsigned short u16;
typedef signed short s16;
typedef unsigned char u8;

#define CFG_MAGIC 0x31504D52   // "RMP1"
#define MAX_RULES 16
#define MAX_T2K   8
#define MAX_K2T   8
#define MAX_K2S   8
#define CFG_VERSION 2
#define CPAD_MAX  156
#define CPAD_DIAG 110          // 156 / sqrt(2): a diagonal at full deflection

// A hook built as Thumb (the IR's, to fit) keeps in ARM what must be: reading the TLS (mrc), and the entries the
// patches call with `bl`; the module's own functions (ARM, at fixed addresses) are called through a register.
#ifndef HOOK_ARM
#define HOOK_ARM
#endif
#ifndef HOOK_FAR
#define HOOK_FAR
#endif

// Signed division: the compiler's (libgcc) unless the module's own is given (the IR module's, to save room).
#ifndef HOOK_DIV
#define HOOK_DIV(a, b) ((a) / (b))
#endif

// Which application runs is asked every 2 s (the system tick runs at 268 111 856 Hz).
#define TITLE_TICKS 536223712u

// Which module gives which keys to the game: HID the buttons and the Circle Pad's directions, IR ZL, ZR and the
// C-Stick's directions. A rule may take keys of one and give keys of the other: each hook sees both modules' keys as
// pressed (the IR hook sends its own to HID, and gets HID's back, with HOOK_CMD_KEYS) and gives the game its own only.
#define KEYS_HID 0xF0000FFFu
#define KEYS_IR  0x0F00C000u
#define HOOK_CMD_KEYS 0x7E      // a HID command no one else uses (HID's own go up to 0x18)
#define HOOK_IR_FRESH_TICKS 26811186u   // 100 ms: older keys from the IR module count as none (it stopped sampling)

typedef struct { u32 press; u32 get; } rule;            // physical keys (all held) -> keys the game sees
typedef struct { u16 x, y, w, h; u32 key; } touch2key;  // touch inside the box -> key (the touch is hidden)
typedef struct { u32 key; u16 x, y; } key2touch;        // keys held -> touch at (x, y) (the keys are hidden)
typedef struct { u32 key; s16 x, y; } key2stick;        // keys held -> the Circle Pad at (x, y) (the keys are hidden)

// 432 bytes, NSA's remapips.c writes it (version 1 was the first 300 alone). In the IR module only the rules, their
// turbos and the dead zone (the C-Stick's) are used.
typedef struct {
    u32 magic;
    u16 version;
    u16 deadzone;   // stick radius treated as centre, 0 = off, < CPAD_MAX
    u8 nrules, nt2k, nk2t;
    u8 stick_mode;  // HID only: circle pad <-> D-pad
    rule rules[MAX_RULES];
    touch2key t2k[MAX_T2K];
    key2touch k2t[MAX_K2T];
    // Version 2:
    u32 turbo[MAX_RULES];   // per rule: 0, or half its period in system ticks (its output is given, then not, ...)
    u8 nk2s;
    u8 pad[3];
    key2stick k2s[MAX_K2S];
} config;

typedef char config_size_check[sizeof(config) == 432 ? 1 : -1];   // NSA writes 432 bytes

// The turbos' state: when each rule's output changes next (the tick's low word: periods are far below its 16 s), which
// ones give it now, and which turbo rules fired in the previous sample.
typedef struct {
    u32 next[MAX_RULES];
    u32 on;
    u32 held;
} turbo_state;

// What the hooks leave for NSA (its remapping's diagnostics, remapdiag.c), in the shared memory NSA maps: the HID's at
// HID_DIAG_OFFSET of HID's, the IR's at IR_DIAG_OFFSET of ir:rst's. Rewritten every sample:
//   0 magic (DIAG_MAGIC_HID or DIAG_MAGIC_IR), 1 DIAG_VERSION, 2 samples (counts up), 3 the global table is valid,
//   4.. the title_state words from titleLow to hist (DIAG_TITLE_WORDS).
// A game's table looked for gives one entry of `hist` (title low, title high, result): the FS error (negative), else
// the bytes read, with DIAG_LOADED when the table was valid and is used.
#define DIAG_MAGIC_HID 0x31444D52u   // "RMD1"
#define DIAG_MAGIC_IR  0x31494D52u   // "RMI1"
#define DIAG_VERSION 1
#define DIAG_HIST 4                  // a power of two
#define DIAG_LOADED 0x40000000u
#define DIAG_TITLE_WORDS (6 + DIAG_HIST * 3)
#define HID_DIAG_OFFSET 0x300        // HID uses its block up to 0x2B0
#define IR_DIAG_OFFSET 0x110         // past the IR hook's keys as pressed (0x100)

// Which application the remapping was chosen for, and its own table.
typedef struct {
    u32 lastLow;        // system tick's low word (with bit 0 set) of the last time pm:dbg was asked (0: never)
    u32 lastHigh;       // unused
    // From here to `hist`: copied to the diagnostics (DIAG_TITLE_WORDS), in this order.
    u32 titleLow;       // the application (0: none, HOME Menu)
    u32 titleHigh;
    u32 haveGame;       // `game` holds that application's own table
    u32 asks;           // pm:dbg asked which application runs
    u32 fails;          // ... and it did not answer (busy, or not Luma's)
    u32 histNext;       // the next entry of `hist`
    u32 hist[DIAG_HIST * 3];
    char path[32];      // "/nsa/remap/<16 hex>.bin"
    char empty[4];      // the SD card archive's empty path
    config game;
} title_state;

static int config_valid(const config* c) {
    return c->magic == CFG_MAGIC && c->version == CFG_VERSION;
}

#ifdef HOOK_HOST
// The host tests provide these (hook_current_title: 1 and the title, 0 for none, -1 when it could not be asked).
s32 hook_current_title(u32* low, u32* high);
s32 hook_read_file(title_state* t, void* out, u32 size, u32 offset, u32* read);
void hook_ticks(u32* low, u32* high);
#else
extern s32 srv_get_handle(u32* out, const char* name, u32 nameLength, u32 flags) HOOK_FAR;   // the module's own

// The srv wrappers copy a name as two words: 8 bytes, word aligned.
static const char pm_name[8] __attribute__((aligned(4))) = "pm:dbg";
static const char fs_name[8] __attribute__((aligned(4))) = "fs:USER";

HOOK_ARM __attribute__((noinline)) static u32* cmdbuf(void) {
    u32* tls;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(tls));
    return tls + 0x20;   // the thread's command buffer, 0x80 into its TLS
}

static inline s32 svc_send(u32 handle) {
    register u32 r0 __asm__("r0") = handle;
    __asm__ volatile("svc 0x32" : "+r"(r0) : : "r1", "r2", "r3", "r12", "memory");
    return (s32) r0;
}

static inline void svc_close(u32 handle) {
    register u32 r0 __asm__("r0") = handle;
    __asm__ volatile("svc 0x23" : "+r"(r0) : : "r1", "r2", "r3", "r12", "memory");
}

static inline void hook_ticks(u32* low, u32* high) {
    register u32 r0 __asm__("r0");
    register u32 r1 __asm__("r1");
    __asm__ volatile("svc 0x28" : "=r"(r0), "=r"(r1) : : "r2", "r3", "r12", "memory");
    *low = r0;
    *high = r1;
}

// Which application runs (pm:dbg's 0x100): 1 and its title, 0 when none runs (HOME Menu), -1 when it could not be asked.
// pm:dbg has two sessions: asked without waiting (flags 1), so a taken one only means trying again later; the module
// never blocks on it.
static s32 hook_current_title(u32* low, u32* high) {
    u32 pm = 0;
    if(srv_get_handle(&pm, pm_name, 6, 1) < 0) {
        return -1;
    }

    u32* cmd = cmdbuf();
    cmd[0] = 0x01000000;   // IPC_MakeHeader(0x100, 0, 0)
    s32 res = svc_send(pm) < 0 ? -1 : (s32) cmd[1] < 0 ? 0 : 1;
    if(res > 0) {
        *low = cmd[2];
        *high = cmd[3];
    }

    svc_close(pm);
    return res;
}

// Reads `size` bytes at `offset` of t->path on the SD card into `out`.
static s32 hook_read_file(title_state* t, void* out, u32 size, u32 offset, u32* read) {
    u32 fs = 0;
    s32 res = srv_get_handle(&fs, fs_name, 7, 1);
    if(res < 0) {
        return res;
    }

    u32* cmd = cmdbuf();
    cmd[0] = 0x08010002;   // FSUSER_Initialize
    cmd[1] = 0x20;         // the caller's process ID (filled in by the kernel)
    res = svc_send(fs);
    if(res >= 0) {
        res = (s32) cmd[1];
    }

    const u32 pathSize = sizeof(t->path);   // load_game's path fills it, its NUL included
    u32 file = 0;
    if(res >= 0) {
        t->empty[0] = 0;
        cmd[0] = 0x08030204;   // FSUSER_OpenFileDirectly
        cmd[1] = 0;            // transaction
        cmd[2] = 9;            // ARCHIVE_SDMC
        cmd[3] = 1;            // PATH_EMPTY
        cmd[4] = 1;
        cmd[5] = 3;            // PATH_ASCII
        cmd[6] = pathSize;
        cmd[7] = 1;            // FS_OPEN_READ
        cmd[8] = 0;
        cmd[9] = (1 << 14) | (2 << 10) | 2;           // static buffer 2: the archive's path
        cmd[10] = (u32) t->empty;
        cmd[11] = (pathSize << 14) | (0 << 10) | 2;   // static buffer 0: the file's path
        cmd[12] = (u32) t->path;
        res = svc_send(fs);
        if(res >= 0) {
            res = (s32) cmd[1];
            if(res >= 0) {
                file = cmd[3];   // only then: a failed reply leaves anything there
            }
        }
    }

    if(res >= 0 && file != 0) {
        cmd[0] = 0x080200C2;   // FSFILE_Read
        cmd[1] = offset;
        cmd[2] = 0;
        cmd[3] = size;
        cmd[4] = (size << 4) | 0x8 | 4;   // a buffer the server writes
        cmd[5] = (u32) out;
        res = svc_send(file);
        if(res >= 0) {
            res = (s32) cmd[1];
            *read = cmd[2];
        }

        cmd[0] = 0x08080000;   // FSFILE_Close
        svc_send(file);
    }

    if(file != 0) {
        svc_close(file);
    }

    svc_close(fs);
    return res;
}
#endif

// The game's own table, when the SD card has one: /nsa/remap/<title ID in upper hex>.bin, at `offset` (the HID's at 0,
// the IR's after it).
static void load_game(title_state* t, u32 offset) {
    u32* w = (u32*) t->path;   // "/nsa/remap/", as words (no string: the rooms are small); path is word aligned
    w[0] = '/' | ('n' << 8) | ('s' << 16) | ((u32) 'a' << 24);
    w[1] = '/' | ('r' << 8) | ('e' << 16) | ((u32) 'm' << 24);
    w[2] = 'a' | ('p' << 8) | ('/' << 16);
    u32 n = 11;

    for(int i = 15; i >= 0; i--) {
        u32 word = i >= 8 ? t->titleHigh : t->titleLow;
        u32 digit = (word >> ((i & 7) * 4)) & 0xF;
        t->path[n++] = (char) (digit + (digit < 10 ? '0' : 'A' - 10));   // no table: the IR hook's room is full
    }

    t->path[n] = '.';   // n = 27: then "bin" and the NUL, one word (path is word aligned)
    *(u32*) (t->path + 28) = 'b' | ('i' << 8) | ('n' << 16);

    u32 read = 0;
    s32 res = hook_read_file(t, &t->game, sizeof(config), offset, &read);
    t->haveGame = res >= 0 && read == sizeof(config) && config_valid(&t->game);
    u32* h = &t->hist[(t->histNext++ & (DIAG_HIST - 1)) * 3];
    h[0] = t->titleLow;
    h[1] = t->titleHigh;
    h[2] = res < 0 ? (u32) res : read | (t->haveGame ? DIAG_LOADED : 0);
}

// The diagnostics block (see DIAG_MAGIC_HID): `block` is in the shared memory, or 0 when it is not mapped yet.
static void diag_write(u32* block, u32 magic, u32 valid, const title_state* t) {
    if(block == 0) {
        return;
    }

    block[0] = magic;
    block[1] = DIAG_VERSION;
    block[2]++;
    block[3] = valid;
    const u32* from = &t->titleLow;
    for(u32 i = 0; i < DIAG_TITLE_WORDS; i++) {
        block[4 + i] = from[i];
    }
}

// Every TITLE_TICKS (and at once the first time): the application that runs now, and its table when it changed.
static void follow_title(title_state* t, u32 offset) {
    u32 low = 0;
    u32 high = 0;
    hook_ticks(&low, &high);
    // The low word alone (the room is small): the difference wraps with it. After a pause of a multiple of its 16 s
    // cycle the next check may wait up to TITLE_TICKS more.
    if(t->lastLow != 0 && low - t->lastLow < TITLE_TICKS) {
        return;
    }

    t->lastLow = low | 1;   // 0 means "never"

    u32 titleLow = 0;
    u32 titleHigh = 0;
    s32 known = hook_current_title(&titleLow, &titleHigh);
    t->asks++;
    if(known < 0) {
        t->fails++;
        return;   // pm:dbg busy: the remapping stays as it is
    }

    if(known == 0) {
        titleLow = titleHigh = 0;   // no application (HOME Menu): the global one
    }

    if(titleLow != t->titleLow || titleHigh != t->titleHigh) {
        t->titleLow = titleLow;
        t->titleHigh = titleHigh;
        t->haveGame = 0;
        if(titleLow != 0 || titleHigh != 0) {
            load_game(t, offset);
        }
    }
}

static u32 isqrt(u32 n) {
    u32 res = 0, bit = 1u << 30;
    while(bit > n) bit >>= 2;
    while(bit) {
        if(n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

// Radial dead zones, rescaled: radius inner..outer maps onto 0..CPAD_MAX, past outer counts as the edge. `zones` is the
// table's halfword: low byte the inner (0 = none), high byte how far in from the edge the outer is (0 = at the edge).
static void apply_deadzone(s16* p, u32 zones) {
    u32 dz = zones & 0xFF, out = CPAD_MAX - (zones >> 8);
    if((s32) out <= (s32) dz) return;   // a damaged table: never divide by zero (it would stop HID)
    s32 x = p[0], y = p[1];
    u32 r = isqrt((u32) (x * x + y * y));
    if(r <= dz) {
        p[0] = p[1] = 0;
        return;
    }
    s32 num = (s32) ((r < out ? r : out) - dz) * CPAD_MAX;
    s32 den = (s32) r * (s32) (out - dz);
    p[0] = (s16) HOOK_DIV(x * num, den);
    p[1] = (s16) HOOK_DIV(y * num, den);
}

// Of the first `n` buttons that touch the screen or hold the Circle Pad (key2touch and key2stick: a key mask, then two
// halfwords; at most 8), the keys of those that have a key of `mask` and are all held in `held`.
__attribute__((unused, noinline)) static u32 bindings_held(const u32* b, u32 n, u32 held, u32 mask) {
    u32 out = 0;
    for(u32 i = 0; i < n && i < 8; i++) {
        u32 key = b[i * 2];
        if((key & mask) != 0 && (held & key) == key) {
            out |= key;
        }
    }

    return out;
}

// Whether any rule takes or gives keys of the module `other` (KEYS_HID or KEYS_IR).
__attribute__((unused)) static int rules_cross(const config* c, u32 other) {
    u32 n = c->nrules < MAX_RULES ? c->nrules : MAX_RULES;
    for(u32 i = 0; i < n; i++) {
        if(((c->rules[i].press | c->rules[i].get) & other) != 0) {
            return 1;
        }
    }

    return 0;
}

// Key rules, in table order (NSA puts combos first): a rule fires when all its keys are held and none of them was taken
// by an earlier rule; its keys are hidden and its output added (a turbo's every other half period, from when it fired).
// `consumed` gets the keys hidden.
static u32 apply_rules(const config* c, turbo_state* ts, u32 keys, u32* consumed) {
    u32 used = 0, produced = 0, fired = 0;
    u32 now = 0, high = 0;
    u32 n = c->nrules < MAX_RULES ? c->nrules : MAX_RULES;
    for(u32 i = 0; i < n; i++) {
        u32 press = c->rules[i].press;
        if(press != 0 && (keys & press) == press && (used & press) == 0) {
            used |= press;
            u32 half = c->turbo[i];
            u32 bit = 1u << i;
            if(half != 0) {
                fired |= bit;
                if(now == 0) {
                    hook_ticks(&now, &high);
                }

                if((ts->held & bit) == 0) {   // just pressed: given at once
                    ts->on |= bit;
                    ts->next[i] = now + half;
                } else if((s32) (now - ts->next[i]) >= 0) {
                    ts->on ^= bit;
                    ts->next[i] += half;
                    if((s32) (now - ts->next[i]) >= 0) {   // late (a pause in sampling): from now
                        ts->next[i] = now + half;
                    }
                }

                if((ts->on & bit) == 0) {
                    continue;
                }
            }

            produced |= c->rules[i].get;
        }
    }

    ts->held = fired;
    *consumed |= used;
    return produced;
}
