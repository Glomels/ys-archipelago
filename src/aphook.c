/*
 * aphook.dll — Complete in-process AP client for Ys I Chronicles.
 *
 * Single DLL handles everything:
 *   - Hooks give_item to intercept vanilla item grants
 *   - Monitors location flags for location checks
 *   - Connects to AP server via WebSocket (WinSock2)
 *   - Sends/receives AP protocol messages
 *   - Guards Darm Tower entry
 *   - Checks goal completion
 *
 * Config file: ap_connect.txt (same directory as the DLL)
 *   server=localhost:38281
 *   slot=Adol
 *   password=
 *
 * Compile (32-bit!):
 *   i686-w64-mingw32-gcc -shared -O2 -o aphook.dll aphook.c -lws2_32 -lkernel32
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "tinf.h"
#include "cJSON.h"
#include "tls.h"

#pragma comment(lib, "ws2_32.lib")

/* ========================================================================= */
/* Minimal JSON Parser                                                       */
/* ========================================================================= */

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

/* Skip a complete JSON value, return pointer past it */
static const char *skip_value(const char *p) {
    p = skip_ws(p);
    if (*p == '"') {
        p++;
        while (*p && *p != '"') { if (*p == '\\') p++; p++; }
        if (*p == '"') p++;
        return p;
    }
    if (*p == '{') {
        int depth = 1; p++;
        while (*p && depth > 0) {
            if (*p == '{') depth++;
            else if (*p == '}') depth--;
            else if (*p == '"') { p++; while (*p && *p != '"') { if (*p == '\\') p++; p++; } }
            p++;
        }
        return p;
    }
    if (*p == '[') {
        int depth = 1; p++;
        while (*p && depth > 0) {
            if (*p == '[') depth++;
            else if (*p == ']') depth--;
            else if (*p == '"') { p++; while (*p && *p != '"') { if (*p == '\\') p++; p++; } }
            p++;
        }
        return p;
    }
    /* number, true, false, null */
    while (*p && *p != ',' && *p != '}' && *p != ']' && *p != ' ' && *p != '\n') p++;
    return p;
}

/* Find key in object, return pointer to value. obj should point at '{' */
static const char *json_find(const char *obj, const char *key) {
    if (!obj) return NULL;
    obj = skip_ws(obj);
    if (*obj != '{') return NULL;
    obj++;
    int keylen = (int)strlen(key);
    while (*obj && *obj != '}') {
        obj = skip_ws(obj);
        if (*obj != '"') break;
        obj++;
        if (strncmp(obj, key, keylen) == 0 && obj[keylen] == '"') {
            obj += keylen + 1;
            obj = skip_ws(obj);
            if (*obj == ':') { obj++; return skip_ws(obj); }
        }
        /* skip this key */
        while (*obj && *obj != '"') { if (*obj == '\\') obj++; obj++; }
        if (*obj == '"') obj++;
        obj = skip_ws(obj);
        if (*obj == ':') obj++;
        obj = skip_value(obj);
        obj = skip_ws(obj);
        if (*obj == ',') obj++;
    }
    return NULL;
}

/* Read a string value, copy into buf. Returns length. */
static int json_read_str(const char *p, char *buf, int maxlen) {
    if (!p || *p != '"') { buf[0] = 0; return 0; }
    p++;
    int i = 0;
    while (*p && *p != '"' && i < maxlen - 1) {
        if (*p == '\\') { p++; }
        buf[i++] = *p++;
    }
    buf[i] = 0;
    return i;
}

/* Read an integer value */
static long json_read_int(const char *p) {
    if (!p) return 0;
    p = skip_ws(p);
    return strtol(p, NULL, 10);
}

/* Read an unsigned integer value */
static unsigned long json_read_uint(const char *p) {
    if (!p) return 0;
    p = skip_ws(p);
    return strtoul(p, NULL, 10);
}

/* Parse an array of integers into out[], return count */
static int json_read_int_array(const char *p, unsigned int *out, int max) {
    if (!p || *p != '[') return 0;
    p++;
    int count = 0;
    while (*p && *p != ']' && count < max) {
        p = skip_ws(p);
        if (*p == ']') break;
        out[count++] = strtoul(p, NULL, 10);
        while (*p && *p != ',' && *p != ']') p++;
        if (*p == ',') p++;
    }
    return count;
}

/* Iterate array: returns pointer to first element. p should point at '[' */
static const char *json_array_first(const char *p) {
    if (!p || *p != '[') return NULL;
    p = skip_ws(p + 1);
    if (*p == ']') return NULL;
    return p;
}

static const char *json_array_next(const char *p) {
    p = skip_value(p);
    p = skip_ws(p);
    if (*p == ',') { p++; return skip_ws(p); }
    return NULL;
}

static const char *json_obj_first(const char *p) {
    if (!p) return NULL;
    p = skip_ws(p);
    if (*p != '{') return NULL;
    p = skip_ws(p + 1);
    return *p == '"' ? p: NULL;
}

static const char *json_key_value(const char *k, char *key, int keylen) {
    json_read_str(k, key, keylen);
    const char *p = skip_ws(skip_value(k));
    if (*p != ':') return NULL;
    return skip_ws(p + 1);
}

static const char *json_obj_next(const char *v) {
    const char *p = skip_ws(skip_value(v));
    if(*p != ',') return NULL;
    return skip_ws(p+1);
}

/* ========================================================================= */
/* Constants                                                                 */
/* ========================================================================= */

#define ITEM_COUNT       52
#define MAX_LOCATIONS    128
#define MAX_TOWER_ITEMS  16
#define MAX_CHECKED      256
#define MAX_ITEM_QUEUE   128
#define POLL_MS          16
#define WS_BUF_SIZE      262144  /* 256 KB */
#define WS_MSG_SIZE      (4 * 1024 * 1024)
#define MSG_BUF_SIZE     65536
#define GIVE_ITEM_ADDR   0x44F850
#define IN_GAME_ADDR     0x53152C
#define GOBAN_FLAG_1     0x531CE4
#define GOBAN_FLAG_2     0x531CE8
#define GOBAN_FLAG_3     0x531CEC
#define GOLD_ADDR        0x53180C

#define HP_ADDR          0x5317FC
#define MAX_HP_ADDR      0x531800

/* Text rendering (reverse-engineered from FPS display code) */
#define DRAW_TEXT_FUNC    0x451370
#define TEXT_STRUCT_ADDR  0x52C900
#define TEXT_OUTPUT_ADDR  0x52CA10
#define RENDER_HOOK_SITE  0x453D1D  /* call 0x452fd0 right after FPS draw */
#define RENDER_ORIG_FUNC  0x452FD0

static volatile DWORD *arr1 = (volatile DWORD *)0x531990;
static volatile DWORD *arr2 = (volatile DWORD *)0x53207C;

/* AP constants */
#define YS1_BASE_ID          0x59530000
#define YS1_LOCATION_BASE_ID 0x59530000

/* ========================================================================= */
/* Location Flag Table                                                       */
/* ========================================================================= */

typedef struct {
    DWORD flag_addr;
    DWORD ap_loc_code;
    int   reverse;      /* 1 = flag goes 1→0 */
    DWORD prev_value;
    BOOL  checked;
} LocEntry;

/* Hardcoded location table — same data as apworld/locations.py */
static LocEntry g_locations[] = {
    {0x531B20, YS1_LOCATION_BASE_ID + 2,   0, 0, FALSE}, /* Slaff's Gift */
    {0x531BB4, YS1_LOCATION_BASE_ID + 1,   0, 0, FALSE}, /* Sara's Gift */
    {0x531BC0, YS1_LOCATION_BASE_ID + 31,  0, 0, FALSE}, /* Franz's Gift */
    {0x531C6C, YS1_LOCATION_BASE_ID + 3,   0, 0, FALSE}, /* Jeba's Gift */
    {0x531CAC, YS1_LOCATION_BASE_ID + 4,   0, 0, FALSE}, /* Silver Bell Reward */
    {0x531B2C, YS1_LOCATION_BASE_ID + 5,   0, 0, FALSE}, /* Slaff's Second Gift */
    {0x531C28, YS1_LOCATION_BASE_ID + 7,   0, 0, FALSE}, /* Golden Vase */
    {0x531894, YS1_LOCATION_BASE_ID + 8,   0, 0, FALSE}, /* Bestiary Potion Chest */
    {0x531898, YS1_LOCATION_BASE_ID + 9,   0, 0, FALSE}, /* Locked Chest */
    {0x531C30, YS1_LOCATION_BASE_ID + 6,   1, 0, FALSE}, /* Southern Roda Tree (REVERSE) */
    {0x5318A0, YS1_LOCATION_BASE_ID + 11,  0, 0, FALSE}, /* Shrine Shield Ring */
    {0x5318A4, YS1_LOCATION_BASE_ID + 10,  0, 0, FALSE}, /* Shrine Ruby */
    {0x5318A8, YS1_LOCATION_BASE_ID + 12,  0, 0, FALSE}, /* Shrine Necklace */
    {0x5318B0, YS1_LOCATION_BASE_ID + 22,  0, 0, FALSE}, /* Shrine B2 Silver Bell */
    {0x5318AC, YS1_LOCATION_BASE_ID + 23,  0, 0, FALSE}, /* Shrine B2 Mask of Eyes */
    {0x5318B4, YS1_LOCATION_BASE_ID + 20,  0, 0, FALSE}, /* Shrine B2 Prison Key */
    {0x5318B8, YS1_LOCATION_BASE_ID + 21,  0, 0, FALSE}, /* Shrine B2 Treasure Box Key */
    {0x5318BC, YS1_LOCATION_BASE_ID + 26,  0, 0, FALSE}, /* Shrine B3 Marble Key */
    {0x5318C0, YS1_LOCATION_BASE_ID + 25,  0, 0, FALSE}, /* Shrine B3 Ivory Key */
    {0x5318C4, YS1_LOCATION_BASE_ID + 28,  0, 0, FALSE}, /* Shrine B3 Silver Shield */
    {0x5318C8, YS1_LOCATION_BASE_ID + 27,  0, 0, FALSE}, /* Shrine B3 Heal Potion */
    {0x5318CC, YS1_LOCATION_BASE_ID + 29,  0, 0, FALSE}, /* Shrine B3 Volume Hadal */
    {0x531950, YS1_LOCATION_BASE_ID + 100, 0, 0, FALSE}, /* Boss: Jenocres */
    {0x5318D0, YS1_LOCATION_BASE_ID + 37,  0, 0, FALSE}, /* Mine F1 Silver Armor */
    {0x5318D4, YS1_LOCATION_BASE_ID + 35,  0, 0, FALSE}, /* Mine F1 Heal Potion */
    {0x5318D8, YS1_LOCATION_BASE_ID + 36,  0, 0, FALSE}, /* Mine F1 Timer Ring */
    {0x5318DC, YS1_LOCATION_BASE_ID + 40,  0, 0, FALSE}, /* Mine B1 Heal Ring */
    {0x5318E0, YS1_LOCATION_BASE_ID + 42,  0, 0, FALSE}, /* Mine B1 Roda Tree Seed */
    {0x5318E4, YS1_LOCATION_BASE_ID + 41,  0, 0, FALSE}, /* Mine B1 Silver Harmonica */
    {0x5318E8, YS1_LOCATION_BASE_ID + 46,  0, 0, FALSE}, /* Mine B2 Heal Potion */
    {0x5318EC, YS1_LOCATION_BASE_ID + 45,  0, 0, FALSE}, /* Mine B2 Darm Key */
    {0x5318F0, YS1_LOCATION_BASE_ID + 47,  0, 0, FALSE}, /* Mine B2 Volume Dabbie */
    {0x531958, YS1_LOCATION_BASE_ID + 101, 0, 0, FALSE}, /* Boss: Nygtilger */
    {0x531AC0, YS1_LOCATION_BASE_ID + 102, 0, 0, FALSE}, /* Boss: Vagullion */
    {0x5318FC, YS1_LOCATION_BASE_ID + 50,  0, 0, FALSE}, /* Tower F2 Heal Potion */
    {0x531900, YS1_LOCATION_BASE_ID + 51,  0, 0, FALSE}, /* Tower F2 Mirror */
    {0x531904, YS1_LOCATION_BASE_ID + 53,  0, 0, FALSE}, /* Tower F2 Evil Ring */
    {0x531944, YS1_LOCATION_BASE_ID + 52,  0, 0, FALSE}, /* Tower F2 Talwar */
    {0x531948, YS1_LOCATION_BASE_ID + 54,  0, 0, FALSE}, /* Tower F4 Reflex */
    {0x53194C, YS1_LOCATION_BASE_ID + 55,  0, 0, FALSE}, /* Tower F6 Large Shield */
    {0x531914, YS1_LOCATION_BASE_ID + 56,  0, 0, FALSE}, /* Tower F7 Silver Sword */
    {0x531968, YS1_LOCATION_BASE_ID + 103, 0, 0, FALSE}, /* Boss: Pictimos */
    {0x531918, YS1_LOCATION_BASE_ID + 62,  0, 0, FALSE}, /* Tower F9 Hammer */
    {0x53191C, YS1_LOCATION_BASE_ID + 63,  0, 0, FALSE}, /* Tower F9 Volume Mesa */
    {0x531920, YS1_LOCATION_BASE_ID + 65,  0, 0, FALSE}, /* Tower F9 Silver Shield */
    {0x531924, YS1_LOCATION_BASE_ID + 68,  0, 0, FALSE}, /* Tower F13 Silver Armor */
    {0x531D38, YS1_LOCATION_BASE_ID + 66,  0, 0, FALSE}, /* Dogi's Gift */
    {0x531D00, YS1_LOCATION_BASE_ID + 67,  0, 0, FALSE}, /* Raba Trade */
    {0x531D64, YS1_LOCATION_BASE_ID + 69,  0, 0, FALSE}, /* Reah's Gift */
    {0x531D58, YS1_LOCATION_BASE_ID + 80,  0, 0, FALSE}, /* Luta Gemma's Gift */
    {0x531928, YS1_LOCATION_BASE_ID + 72,  0, 0, FALSE}, /* Tower F14 Rod */
    {0x53192C, YS1_LOCATION_BASE_ID + 73,  0, 0, FALSE}, /* Tower F14 Volume Gemma */
    {0x531978, YS1_LOCATION_BASE_ID + 104, 0, 0, FALSE}, /* Boss: Khonsclard */
    {0x531930, YS1_LOCATION_BASE_ID + 75,  0, 0, FALSE}, /* Tower F15 Battle Shield */
    {0x531934, YS1_LOCATION_BASE_ID + 78,  0, 0, FALSE}, /* Tower F17 Heal Potion */
    {0x531938, YS1_LOCATION_BASE_ID + 76,  0, 0, FALSE}, /* Tower F19 Battle Armor */
    {0x53193C, YS1_LOCATION_BASE_ID + 77,  0, 0, FALSE}, /* Tower F20 Flame Sword */
    {0x531ACC, YS1_LOCATION_BASE_ID + 105, 0, 0, FALSE}, /* Boss: Yogleks & Omulgun */
    {0x531A98, YS1_LOCATION_BASE_ID + 106, 0, 0, FALSE}, /* Boss: Dark Fact */
};
#define NUM_LOCATIONS (sizeof(g_locations) / sizeof(g_locations[0]))

/* AP item code → game_id mapping */
static const struct { unsigned int ap_code; int game_id; } g_item_map[] = {
    {YS1_BASE_ID + 1,   0},  /* Short Sword */
    {YS1_BASE_ID + 2,   1},  /* Long Sword */
    {YS1_BASE_ID + 3,   2},  /* Talwar */
    {YS1_BASE_ID + 4,   3},  /* Silver Sword */
    {YS1_BASE_ID + 5,   4},  /* Flame Sword */
    {YS1_BASE_ID + 20,  5},  /* Small Shield */
    {YS1_BASE_ID + 21,  6},  /* Middle Shield */
    {YS1_BASE_ID + 22,  7},  /* Large Shield */
    {YS1_BASE_ID + 23,  8},  /* Battle Shield */
    {YS1_BASE_ID + 24,  9},  /* Silver Shield */
    {YS1_BASE_ID + 10, 10},  /* Chain Mail */
    {YS1_BASE_ID + 11, 11},  /* Plate Mail */
    {YS1_BASE_ID + 12, 12},  /* Reflex */
    {YS1_BASE_ID + 13, 13},  /* Silver Armor */
    {YS1_BASE_ID + 14, 14},  /* Battle Armor */
    {YS1_BASE_ID + 30, 15},  /* Power Ring */
    {YS1_BASE_ID + 31, 16},  /* Shield Ring */
    {YS1_BASE_ID + 32, 17},  /* Timer Ring */
    {YS1_BASE_ID + 33, 18},  /* Heal Ring */
    {YS1_BASE_ID + 34, 19},  /* Evil Ring */
    {YS1_BASE_ID + 40, 20},  /* Book of Ys (Hadal) */
    {YS1_BASE_ID + 41, 21},  /* Book of Ys (Tovah) */
    {YS1_BASE_ID + 42, 22},  /* Book of Ys (Dabbie) */
    {YS1_BASE_ID + 43, 23},  /* Book of Ys (Mesa) */
    {YS1_BASE_ID + 44, 24},  /* Book of Ys (Gemma) */
    {YS1_BASE_ID + 45, 25},  /* Book of Ys (Fact) */
    {YS1_BASE_ID + 50, 26},  /* Treasure Box Key */
    {YS1_BASE_ID + 51, 27},  /* Prison Key */
    {YS1_BASE_ID + 52, 28},  /* Shrine Key */
    {YS1_BASE_ID + 53, 29},  /* Ivory Key */
    {YS1_BASE_ID + 54, 30},  /* Marble Key */
    {YS1_BASE_ID + 55, 31},  /* Darm Key */
    {YS1_BASE_ID + 60, 32},  /* Sara's Crystal */
    {YS1_BASE_ID + 61, 33},  /* Roda Tree Seed */
    {YS1_BASE_ID + 62, 34},  /* Silver Bell */
    {YS1_BASE_ID + 63, 35},  /* Silver Harmonica */
    {YS1_BASE_ID + 64, 36},  /* Idol */
    {YS1_BASE_ID + 65, 37},  /* Rod */
    {YS1_BASE_ID + 66, 38},  /* Monocle */
    {YS1_BASE_ID + 67, 39},  /* Blue Amulet */
    {YS1_BASE_ID + 83, 40},  /* Ruby */
    {YS1_BASE_ID + 85, 42},  /* Necklace */
    {YS1_BASE_ID + 84, 43},  /* Golden Vase */
    {YS1_BASE_ID + 80, 44},  /* Heal Potion */
    {YS1_BASE_ID + 81, 45},  /* Mirror */
    {YS1_BASE_ID + 70, 46},  /* Hammer */
    {YS1_BASE_ID + 82, 47},  /* Wing */
    {YS1_BASE_ID + 68, 48},  /* Mask of Eyes */
    {YS1_BASE_ID + 69, 49},  /* Blue Necklace */
    {YS1_BASE_ID + 71, 41},  /* Sapphire Ring */
    {YS1_BASE_ID + 86, 50},  /* Bestiary Potion */
    {YS1_BASE_ID + 87, 51},  /* Piece of Paper */
};
#define NUM_ITEMS (sizeof(g_item_map) / sizeof(g_item_map[0]))

static int ap_code_to_game_id(unsigned int ap_code) {
    for (int i = 0; i < (int)NUM_ITEMS; i++)
        if (g_item_map[i].ap_code == ap_code) return g_item_map[i].game_id;
    return -1;
}

/* Shop location table: game_id → AP location code */
#define SHOP_CALLER_LO  0x493400
#define SHOP_CALLER_HI  0x494100

static const struct { int game_id; DWORD ap_loc_code; } g_shop_locs[] = {
    { 41, YS1_LOCATION_BASE_ID + 200},  /* Pim - Sapphire Ring */
    { 47, YS1_LOCATION_BASE_ID + 201},  /* Pim - Mirror */
    { 45, YS1_LOCATION_BASE_ID + 202},  /* Pim - Wing */
    {  0, YS1_LOCATION_BASE_ID + 210},  /* Shop - Short Sword */
    {  1, YS1_LOCATION_BASE_ID + 211},  /* Shop - Long Sword */
    {  2, YS1_LOCATION_BASE_ID + 212},  /* Shop - Talwar */
    {  5, YS1_LOCATION_BASE_ID + 213},  /* Shop - Small Shield */
    {  6, YS1_LOCATION_BASE_ID + 214},  /* Shop - Middle Shield */
    {  7, YS1_LOCATION_BASE_ID + 215},  /* Shop - Large Shield */
    { 10, YS1_LOCATION_BASE_ID + 216},  /* Shop - Chain Mail */
    { 11, YS1_LOCATION_BASE_ID + 217},  /* Shop - Plate Mail */
    { 12, YS1_LOCATION_BASE_ID + 218},  /* Shop - Reflex */
    { 44, YS1_LOCATION_BASE_ID + 219},  /* Shop - Heal Potion */
};
#define NUM_SHOP_LOCS (sizeof(g_shop_locs) / sizeof(g_shop_locs[0]))

/* Track which shop locations have been checked */
static volatile BOOL shop_checked[NUM_SHOP_LOCS];

static int shop_loc_index(int game_id) {
    for (int i = 0; i < (int)NUM_SHOP_LOCS; i++)
        if (g_shop_locs[i].game_id == game_id) return i;
    return -1;
}

/* ========================================================================= */
/* Shared State (protected by critical sections)                             */
/* ========================================================================= */

/* Location checks: monitor → network */
static DWORD pending_locs[MAX_CHECKED];
static int num_pending_locs = 0;
static CRITICAL_SECTION loc_cs;

/* Item receives: network → monitor */
typedef struct { int index; int game_id; } ItemQueueEntry;
static ItemQueueEntry item_queue[MAX_ITEM_QUEUE];
static int item_queue_count = 0;
static CRITICAL_SECTION item_cs;

/* AP state (written by network thread) */
static volatile int ap_slot = 0;
static volatile int ap_goal = 0;
static volatile BOOL ap_connected = FALSE;
static volatile BOOL ap_connected_once = FALSE;
static volatile BOOL ap_goal_complete = FALSE;
static volatile BOOL ap_deathlink = FALSE;
static volatile LONG death_in = 0;
static volatile LONG death_out = 0;

static BOOL death_from_link = FALSE;
static int ap_received_index = 0;

#define MAX_PLAYERS 256
static char player_names[MAX_PLAYERS][16];

typedef struct { long long id; char *name; } NameEntry;
typedef struct { NameEntry *e; int count, cap; } NameTable;
static NameTable item_names, loc_names;

static void names_add(NameTable *t, long long id, const char *name) {
    if (t->count == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 1024;
        t->e = realloc(t->e, t->cap * sizeof(NameEntry));
    }
    t->e[t->count].id = id;
    t->e[t->count].name = _strdup(name);
    t->count++;
}

static const char *names_find(NameTable *t, long long id) {
    for (int i = 0; i < t->count; i++)
        if (t->e[i].id == id) return t->e[i].name;
    return NULL;
}

static void names_load(NameTable *t, cJSON *obj) {
    cJSON *kv;
    cJSON_ArrayForEach(kv, obj) {
        if(cJSON_IsNumber(kv))
            names_add(t, (long long)kv->valuedouble, kv->string);
    }
}

/* Tower items from slot_data */
static int tower_items[MAX_TOWER_ITEMS];
static int num_tower_items = 0;

/* Hook state */
static volatile LONG ap_giving = 0;
static volatile LONG hook_active = 0;
static BYTE trampoline[16];
static volatile BOOL permitted[ITEM_COUNT];

/* On-screen status text (updated by network thread)
 * Color via inline codes: #XY sets color to hex byte XY
 * (parsed by game's text renderer at 0x451370) */

static volatile LONG console_open = 0;

#define CANVAS_H 270
#define CANVAS_W 480
#define CHAR_W 4
#define LINE_H 14
#define CON_BOTTOM 40
#define CON_X 16
#define CON_LINES 10
#define CON_WIDTH 96
#define CON_WRAP 90
#define COL_MARK '\x01'
#define COL_TEXT 0x0E
#define COL_ITEM 0x25
#define COL_LOC 0x02
#define COL_PLAYER 0x10
#define COL_FOUND 0x05
#define COL_PRIORITY 0x19
#define COL_AVOID 0x03
#define CON_ROW 192
#define TOAST_MS 3000
static char con_input[CON_WIDTH];
static char con_last[CON_WIDTH];
static char con_hist[CON_LINES][CON_ROW];
static char say_pending[CON_WIDTH];
static DWORD con_hist_time[CON_LINES];
static CRITICAL_SECTION con_cs;
static volatile LONG swallow_char = 0;

enum {CON_HOST, CON_SLOT, CON_PASS, CON_CHAT};
static volatile LONG con_mode = CON_HOST;
static volatile LONG connect_requested = 0;

/* Config */
static char cfg_host[256] = "localhost";
static int  cfg_port = 38281;
static char cfg_slot[64] = "Adol";
static char cfg_password[64] = "";

enum { SCHEME_AUTO, SCHEME_WSS, SCHEME_WS };
static int cfg_scheme = SCHEME_AUTO;

/* Paths resolved at load time (relative to DLL location) */
static char g_log_path[MAX_PATH];
static char g_config_path[MAX_PATH];
static char g_base_dir[MAX_PATH];

static FILE *g_log = NULL;

/* ========================================================================= */
/* Logging                                                                   */
/* ========================================================================= */

static void log_msg(const char *fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d.%03d] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    vfprintf(g_log, fmt, ap);
    fprintf(g_log, "\n");
    fflush(g_log);
    va_end(ap);
}

static void con_print_ex(const char *text, BOOL toast) {
    EnterCriticalSection(&con_cs);
    for (int i = 0; i < CON_LINES - 1; i++) {
        memcpy(con_hist[i], con_hist[i + 1], CON_ROW);
        con_hist_time[i] = con_hist_time[i + 1];
    }
    snprintf(con_hist[CON_LINES - 1], CON_ROW, "%s", text);
    con_hist_time[CON_LINES - 1] = (toast && !console_open) ? GetTickCount() : 0;
    LeaveCriticalSection(&con_cs);
}

static void con_print(const char *text) { con_print_ex(text, TRUE); }

static void con_printf(const char *fmt, ...){
    char buf[CON_WIDTH];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    con_print(buf);
}

static void parse_server(char *val) {
    if(strncmp(val, "wss://", 6) == 0) { cfg_scheme = SCHEME_WSS; val += 6; }
    else if (strncmp(val, "ws://", 5) == 0) { cfg_scheme = SCHEME_WS; val += 5; }
    else cfg_scheme = SCHEME_AUTO;

    char *colon = strchr(val, ':');
    if(colon) {
        *colon = 0;
        cfg_port = atoi(colon + 1);
    }
    snprintf(cfg_host, sizeof(cfg_host), "%s", val);
}

static void con_submit(char *line) {
    switch (con_mode) {
        case CON_HOST:
            if(line[0]) parse_server(line);
            con_mode = CON_SLOT;
            break;
        case CON_SLOT:
            if(line[0]) snprintf(cfg_slot, sizeof(cfg_slot), "%s", line);
            con_mode = CON_PASS;
            break;
        case CON_PASS:
            if(line[0]) snprintf(cfg_password, sizeof(cfg_password), "%s", line);
            con_mode = CON_CHAT;
            con_printf("Connecting to %s:%d as %s...", cfg_host, cfg_port, cfg_slot);
            InterlockedExchange(&connect_requested, 1);
            break;
        case CON_CHAT:
            if(strcmp(line, "/connect") == 0) {
                InterlockedExchange(&connect_requested, 0);
                ap_connected_once = FALSE;
                con_mode = CON_HOST;
                break;
            }
            if(!ap_connected) { con_print("#0CNot connected"); break; }
            EnterCriticalSection(&con_cs);
            snprintf(say_pending, sizeof(say_pending), "%s", line);
            LeaveCriticalSection(&con_cs);
            break;
    }
}

/* ========================================================================= */
/* Item Hook (give_item at 0x44F850)                                         */
/* ========================================================================= */

typedef void (__attribute__((fastcall)) *give_item_fn)(int game_id, int value);
static give_item_fn call_original;

void __attribute__((fastcall)) hook_give_item(int game_id, int value) {
    if (InterlockedCompareExchange(&ap_giving, 0, 0) ||
        !InterlockedCompareExchange(&hook_active, 0, 0)) {
        call_original(game_id, value);
        return;
    }
    if (game_id < 0 || game_id >= ITEM_COUNT) {
        call_original(game_id, value);
        return;
    }

    unsigned int caller = (unsigned int)(uintptr_t)__builtin_return_address(0);

    /* Shop purchase detection */
    if (caller >= SHOP_CALLER_LO && caller < SHOP_CALLER_HI) {
        int idx = shop_loc_index(game_id);
        if (idx >= 0 && !shop_checked[idx]) {
            /* First purchase → AP location check */
            shop_checked[idx] = TRUE;
            log_msg("SHOP CHECK game_id=%d loc=0x%08X caller=0x%08X",
                    game_id, g_shop_locs[idx].ap_loc_code, caller);
            EnterCriticalSection(&loc_cs);
            if (num_pending_locs < MAX_CHECKED)
                pending_locs[num_pending_locs++] = g_shop_locs[idx].ap_loc_code;
            LeaveCriticalSection(&loc_cs);
            return; /* intercept: don't give vanilla item */
        }
        /* Already checked or unknown shop item → allow through */
        call_original(game_id, value);
        permitted[game_id] = TRUE;
        log_msg("SHOP REPEAT game_id=%d caller=0x%08X", game_id, caller);
        return;
    }

    if (permitted[game_id]) {
        call_original(game_id, value);
        return;
    }
    log_msg("INTERCEPT game_id=%d caller=0x%08X", game_id, caller);
}

static BOOL install_hook(void) {
    DWORD old_protect;
    BYTE orig[8];
    memcpy(orig, (void *)GIVE_ITEM_ADDR, 8);

    if (!VirtualProtect(trampoline, sizeof(trampoline),
                        PAGE_EXECUTE_READWRITE, &old_protect))
        return FALSE;
    memcpy(trampoline, orig, 8);
    trampoline[8] = 0xE9;
    *(DWORD *)(trampoline + 9) =
        (DWORD)(GIVE_ITEM_ADDR + 8) - (DWORD)(uintptr_t)(trampoline + 13);
    call_original = (give_item_fn)(uintptr_t)trampoline;

    if (!VirtualProtect((void *)GIVE_ITEM_ADDR, 8,
                        PAGE_EXECUTE_READWRITE, &old_protect))
        return FALSE;
    *(BYTE *)GIVE_ITEM_ADDR = 0xE9;
    *(DWORD *)(GIVE_ITEM_ADDR + 1) =
        (DWORD)(uintptr_t)hook_give_item - (GIVE_ITEM_ADDR + 5);
    memset((void *)(GIVE_ITEM_ADDR + 5), 0x90, 3);
    FlushInstructionCache(GetCurrentProcess(), (void *)GIVE_ITEM_ADDR, 8);

    log_msg("hook installed at 0x%08X", GIVE_ITEM_ADDR);
    return TRUE;
}

static void ap_give(int game_id) {
    if (game_id < 0 || game_id >= ITEM_COUNT) return;
    InterlockedExchange(&ap_giving, 1);
    call_original(game_id, 1);
    InterlockedExchange(&ap_giving, 0);
    permitted[game_id] = TRUE;
    log_msg("AP_GIVE game_id=%d", game_id);
}

/* ========================================================================= */
/* On-Screen Status Display (hooked into FPS render path)                    */
/* ========================================================================= */

/*
 * The game draws FPS text at 0x453CD8 using:
 *   ecx = 0x52C900 (text renderer object)
 *   push output_buf, x, y, text, flags → call 0x451370
 * Right after that, it calls 0x452FD0 (at address 0x453D1D).
 * We detour that call to also draw our AP status text.
 *
 * draw_text is __thiscall: ecx = this, callee cleans stack.
 * Signature: void draw_text(void *this, void *output, int x, int y,
 *                           const char *text, int flags)
 */

typedef void (__attribute__((thiscall)) *draw_text_fn)(
    void *self, void *output, int x, int y, const char *text, int flags);

static draw_text_fn game_draw_text = (draw_text_fn)DRAW_TEXT_FUNC;

static void draw_ap_status(void) {
    void *text_struct = (void *)TEXT_STRUCT_ADDR;
    void *text_output = (void *)TEXT_OUTPUT_ADDR;

    /* Save text struct fields we modify */
    DWORD save_opacity  = *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x54);
    DWORD save_align    = *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x28);
    DWORD save_maxchars = *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x24);

    /* Set up text struct fields (same pattern as FPS code) */
    *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x54) = 0x10;  /* opacity */
    *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x28) = 2;          /* alignment */
    *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x24) = 0x7FFFFFFF; /* max chars */

    /* Restore text struct fields */
    *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x54) = save_opacity;
    *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x28) = save_align;
    *(volatile DWORD *)(TEXT_STRUCT_ADDR + 0x24) = save_maxchars;
}

static void con_status(char *buf, size_t cap) {
    if(ap_connected)
        snprintf(buf, cap, "#%02XConnected: %s @ %s:%d", COL_LOC, cfg_slot, cfg_host, cfg_port);
    else if (connect_requested)
        snprintf(buf, cap, "#0EConnecting to %s:%d...", cfg_host, cfg_port);
    else
        snprintf(buf, cap, "#19Not connected");
}

static void draw_console(void) {
    BOOL open = console_open;
    DWORD now = GetTickCount();

    if(!open && now - con_hist_time[CON_LINES - 1] >= TOAST_MS) return;

    void *ts = (void *)TEXT_STRUCT_ADDR;
    void *out = (void *)TEXT_OUTPUT_ADDR;
    volatile DWORD *f = (volatile DWORD *)TEXT_STRUCT_ADDR;

    DWORD s_op = f[0x54/4], s_al = f[0x28/4], s_mx = f[0x24/4];
    f[0x54/4] = 0x10;
    f[0x28/4] = 0;
    f[0x24/4] = 0x7FFFFFFF;

    char hist[CON_LINES][CON_ROW + 8], input[CON_WIDTH];

    DWORD times[CON_LINES];

    EnterCriticalSection(&con_cs);
    for (int i = 0; i < CON_LINES; i++) {
        snprintf(hist[i], sizeof(hist[i]), "#0E%s", con_hist[i]);
        times[i] = con_hist_time[i];
    }    
    snprintf(input, sizeof(input), ">> %s_", con_input);
    if(con_mode == CON_HOST)
        snprintf(input, sizeof(input), "Host [%s:%d]: %s_", cfg_host, cfg_port, con_input);
    else if (con_mode == CON_SLOT)
        snprintf(input, sizeof(input), "Slot [%s]: %s_", cfg_slot, con_input);
    else if (con_mode == CON_PASS) {
        char stars[CON_WIDTH];
        size_t n = strlen(con_input);
        memset(stars, '*', n);
        stars[n] = 0;
        snprintf(input, sizeof(input), "Password: %s_", stars);
    }
    else snprintf(input, sizeof(input), ">> %s_", con_input);
    LeaveCriticalSection(&con_cs);

    int y_input = CANVAS_H - CON_BOTTOM - LINE_H;
    for(int i = 0; i < CON_LINES; i++) {
        if(!open && now - times[i] >= TOAST_MS) continue;
        int y = y_input - (CON_LINES - i) * LINE_H;
        game_draw_text(ts, out, CON_X, y, hist[i], 0);
    }
    if(open){
        game_draw_text(ts, out, CON_X, y_input, input, 0);
        char status[128];
        con_status(status, sizeof(status));
        int w = ((int)strlen(status) - 3) * CHAR_W;
        game_draw_text(ts, out, (CANVAS_W - w) / 2, LINE_H, status, 0);
    }

    f[0x54/4] = s_op; f[0x28/4] = s_al; f[0x24/4] = s_mx;
}

static WNDPROC orig_wndproc;

static LRESULT CALLBACK con_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if(msg == WM_KEYDOWN && wp == VK_OEM_3) {
        InterlockedExchange(&console_open, !console_open);
        EnterCriticalSection(&con_cs);
        for (int i = 0; i < CON_LINES; i++) con_hist_time[i] = 0;
        LeaveCriticalSection(&con_cs);
        swallow_char = 1;
        return 0;
    }
    if(msg == WM_KEYUP && wp == VK_OEM_3) return 0;
    if(msg == WM_CHAR && swallow_char) { swallow_char = 0; return 0; }

    if(console_open) {
        if(msg == WM_CHAR) {
            char c = (char)wp;
            EnterCriticalSection(&con_cs);
            size_t n = strlen(con_input);
            if(c == '\b') {
                if(n > 0) con_input[n - 1] = 0;
            } else if(c == '\r') {
                char line[CON_WIDTH];
                snprintf(line, sizeof(line), "%s", con_input);
                con_input[0] = 0;
                LeaveCriticalSection(&con_cs);
                if(con_mode != CON_PASS) log_msg("[con] submit: %s", line);
                con_submit(line);
                return 0;
            } else if (c >= 32 && c <= 126 && c != '#' && n <CON_WIDTH - 1) {
                con_input[n] = c;
                con_input[n + 1] = 0;
            }
            LeaveCriticalSection(&con_cs);
            return 0;
        }
        if(msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP)
            return 0;
    }
    return CallWindowProcA(orig_wndproc, h, msg, wp, lp);
}

static BOOL CALLBACK find_game_window(HWND hwnd, LPARAM lparam) {
    DWORD pid;
    GetWindowThreadProcessId(hwnd, &pid);
    if(pid == GetCurrentProcessId() && IsWindowVisible(hwnd)) {
        *(HWND *)lparam = hwnd;
        return FALSE;
    }
    return TRUE;
}

static void hook_dinput_keyboard(void);

static DWORD WINAPI console_thread(LPVOID param) {
    (void)param;
    HWND hwnd = NULL;
    while(!hwnd) {
        EnumWindows(find_game_window, (LPARAM)&hwnd);
        if(!hwnd) Sleep(200);
    }
    char cls[64];
    GetClassNameA(hwnd, cls, sizeof(cls));
    log_msg("game window %p class=%s", (void *)hwnd, cls);

    orig_wndproc = (WNDPROC)SetWindowLongPtrA(hwnd, GWLP_WNDPROC, (LONG_PTR)con_wndproc);
    log_msg("wndproc hooked, orig=%p", (void *)orig_wndproc);

    hook_dinput_keyboard();

    return 0;
}

#define IAT_GETKEYSTATE 0x4CF288
#define IAT_GETASYNCKEYSTATE 0x4CF28C

typedef SHORT (WINAPI *keystate_fn)(int);
static keystate_fn real_GetKeyState;
static keystate_fn real_GetAsyncKeyState;

static SHORT WINAPI my_GetKeyState(int vk) {
    if (console_open) return 0;
    return real_GetKeyState(vk);
}

static SHORT WINAPI my_GetAsyncKeyState(int vk) {
    if (console_open) return 0;
    return real_GetAsyncKeyState(vk);
}

#define GAME_OBJ_PTR 0x54BD84
#define INPUT_OFF 0x1B80
#define DI_KBD_OFF 8

typedef HRESULT (WINAPI *getstate_fn)(void *self, DWORD size, void *data);
static getstate_fn real_GetDeviceState;

static HRESULT WINAPI my_GetDeviceState(void *self, DWORD size, void *data) {
    HRESULT hr = real_GetDeviceState(self, size, data);
    if (console_open && size == 256 && hr == 0)
        memset(data, 0, size);
    return hr;
}

static void hook_dinput_keyboard(void) {
    void *dev = NULL;
    for (int tries = 0; !dev && tries < 300; tries++) {
        DWORD base = *(volatile DWORD *)GAME_OBJ_PTR;
        if (base) dev = *(void * volatile *)(base + INPUT_OFF + DI_KBD_OFF);
        if (!dev) Sleep(100);
    }
    if (!dev) { log_msg("DirectInput keyboard not found"); return; }

    void **vtbl = *(void ***)dev;
    void **slot = &vtbl[9];
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old);
    real_GetDeviceState = (getstate_fn)*slot;
    *slot = (void *)my_GetDeviceState;
    VirtualProtect(slot, sizeof(void *), old, &old);
    log_msg("DirectInput keyboard hooked, dev=%p", dev);
}

static BOOL patch_iat_slot(DWORD slot_addr, const char *func, void *mine, void **real) {
    void **slot = (void **)slot_addr;
    void *expected = (void *)GetProcAddress(GetModuleHandleA("user32.dll"), func);
    if (*slot != expected) {
        log_msg("IAT %s: slot 0x%08X has %p, expected %p", func, slot_addr, *slot, expected);
        return FALSE;
    }
    DWORD old;
    VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old);
    *real = *slot;
    *slot = mine;
    VirtualProtect(slot, sizeof(void *), old, &old);
    log_msg("IAT %s patched", func);
    return TRUE;
}

/* Naked-ish trampoline: call original function, then draw status */
static void __cdecl render_hook_impl(void) {
    ((void (__cdecl *)(void))RENDER_ORIG_FUNC)();
    draw_ap_status();
    draw_console();
}

static BOOL install_render_hook(void) {
    DWORD old_protect;
    BYTE *site = (BYTE *)RENDER_HOOK_SITE;

    /* Verify it's a call instruction (E8) */
    if (*site != 0xE8) {
        log_msg("render hook: expected E8 at 0x%08X, got 0x%02X", RENDER_HOOK_SITE, *site);
        return FALSE;
    }

    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old_protect))
        return FALSE;

    /* Patch relative call target: E8 [new_offset] */
    DWORD new_target = (DWORD)(uintptr_t)render_hook_impl;
    DWORD new_offset = new_target - (RENDER_HOOK_SITE + 5);
    *(DWORD *)(site + 1) = new_offset;

    FlushInstructionCache(GetCurrentProcess(), site, 5);
    VirtualProtect(site, 5, old_protect, &old_protect);

    log_msg("render hook installed at 0x%08X", RENDER_HOOK_SITE);
    return TRUE;
}

/* ========================================================================= */
/* WebSocket Client (WinSock2)                                               */
/* ========================================================================= */

static SOCKET ws_sock = INVALID_SOCKET;
static char ws_recv_buf[WS_BUF_SIZE];
static int ws_recv_len = 0;

static BOOL ws_tls = FALSE;

static int net_send(const char *buf, int len) {
    return ws_tls ? tls_send(buf, len) : send(ws_sock, buf, len, 0);
}

static int net_recv(char *buf, int len) {
    return ws_tls ? tls_recv(buf, len) : recv(ws_sock, buf, len, 0);
}

/* Base64 encode (minimal, for WebSocket key) */
static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void base64_encode(const BYTE *in, int len, char *out) {
    int i, j = 0;
    for (i = 0; i < len - 2; i += 3) {
        out[j++] = b64[(in[i] >> 2) & 0x3F];
        out[j++] = b64[((in[i] & 0x3) << 4) | (in[i+1] >> 4)];
        out[j++] = b64[((in[i+1] & 0xF) << 2) | (in[i+2] >> 6)];
        out[j++] = b64[in[i+2] & 0x3F];
    }
    if (i < len) {
        out[j++] = b64[(in[i] >> 2) & 0x3F];
        if (i + 1 < len) {
            out[j++] = b64[((in[i] & 0x3) << 4) | (in[i+1] >> 4)];
            out[j++] = b64[((in[i+1] & 0xF) << 2)];
        } else {
            out[j++] = b64[((in[i] & 0x3) << 4)];
            out[j++] = '=';
        }
        out[j++] = '=';
    }
    out[j] = 0;
}

static BOOL ws_connect(const char *host, int port, BOOL use_tls) {
    struct addrinfo hints, *res;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        log_msg("getaddrinfo failed for %s:%d", host, port);
        return FALSE;
    }

    ws_sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (ws_sock == INVALID_SOCKET) {
        freeaddrinfo(res);
        return FALSE;
    }

    if (connect(ws_sock, res->ai_addr, (int)res->ai_addrlen) != 0) {
        log_msg("connect failed to %s:%d", host, port);
        closesocket(ws_sock);
        ws_sock = INVALID_SOCKET;
        freeaddrinfo(res);
        return FALSE;
    }
    freeaddrinfo(res);
    ws_tls = FALSE;
    if(use_tls) {
        if(!tls_connect(ws_sock, host)) {
            log_msg("TLS handshake with %s failed (0x%08lX)", host, (unsigned long)tls_last_status());
            closesocket(ws_sock);
            ws_sock = INVALID_SOCKET;
            return FALSE;
        }
        ws_tls = TRUE;
        log_msg("TLS established with %s", host);
    }

    /* WebSocket handshake */
    BYTE key_bytes[16];
    srand((unsigned)GetTickCount());
    for (int i = 0; i < 16; i++) key_bytes[i] = (BYTE)(rand() & 0xFF);
    char ws_key[32];
    base64_encode(key_bytes, 16, ws_key);

    char req[512];
    int req_len = snprintf(req, sizeof(req),
        "GET / HTTP/1.1\r\n"
        "Host: %s:%d\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Extensions: permessage-deflate; client_no_context_takeover; server_no_context_takeover\r\n"
        "\r\n", host, port, ws_key);

    net_send(req, req_len);

    char resp[1024];
    int resp_len = net_recv(resp, sizeof(resp) - 1);
    if (resp_len <= 0) {
        closesocket(ws_sock);
        ws_sock = INVALID_SOCKET;
        return FALSE;
    }
    resp[resp_len] = 0;

    if (!strstr(resp, "101")) {
        log_msg("WebSocket handshake failed: %s", resp);
        closesocket(ws_sock);
        ws_sock = INVALID_SOCKET;
        return FALSE;
    }

    log_msg("compression %s", strstr(resp, "permessage-deflate") ? "accepted" : "declined");

    ws_recv_len = 0;
    char *body = strstr(resp, "\r\n\r\n");
    if (body) {
        body += 4;
        int extra = resp_len - (int)(body - resp);
        if (extra > 0) {
            memcpy(ws_recv_buf, body, extra);
            ws_recv_len = extra;
        }
    }
    log_msg("WebSocket connected to %s:%d", host, port);
    return TRUE;
}

static BOOL ws_send_text(const char *text, int len) {
    if (ws_sock == INVALID_SOCKET) return FALSE;

    BYTE header[14];
    int hlen = 0;
    DWORD mask_key = GetTickCount();

    header[0] = 0x81; /* FIN + text opcode */

    if (len < 126) {
        header[1] = 0x80 | (BYTE)len; /* MASK bit + length */
        hlen = 2;
    } else if (len < 65536) {
        header[1] = 0x80 | 126;
        header[2] = (BYTE)(len >> 8);
        header[3] = (BYTE)(len & 0xFF);
        hlen = 4;
    } else {
        header[1] = 0x80 | 127;
        memset(header + 2, 0, 4);
        header[6] = (BYTE)((len >> 24) & 0xFF);
        header[7] = (BYTE)((len >> 16) & 0xFF);
        header[8] = (BYTE)((len >> 8) & 0xFF);
        header[9] = (BYTE)(len & 0xFF);
        hlen = 10;
    }

    /* Append mask key */
    memcpy(header + hlen, &mask_key, 4);
    hlen += 4;

    /* Send header */
    if (net_send((char *)header, hlen) != hlen) return FALSE;

    /* Mask and send payload */
    BYTE *masked = (BYTE *)malloc(len);
    BYTE *mk = (BYTE *)&mask_key;
    for (int i = 0; i < len; i++)
        masked[i] = ((BYTE *)text)[i] ^ mk[i & 3];

    int sent = net_send((char *)masked, len);
    free(masked);
    return sent == len;
}

/* Ensure we have at least 'need' bytes in ws_recv_buf.
 * Returns: 1 = OK, 0 = timeout, -1 = error/disconnect */
static int ws_fill(int need) {
    while (ws_recv_len < need) {
        int n = net_recv(ws_recv_buf + ws_recv_len,
                     WS_BUF_SIZE - ws_recv_len);
        if (n > 0) {
            ws_recv_len += n;
            continue;
        }
        if (n == 0) return -1; /* connection closed */
        int err = WSAGetLastError();
        if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) return 0;
        return -1;
    }
    return 1;
}

/* Receive one WebSocket text frame.
 * Returns payload length, 0 on timeout, -1 on error.
 * Payload is written to 'out' (null-terminated). */
static int ws_recv_text(char *out, int maxlen) {
    for (;;) {
        int rc = ws_fill(2);
        if (rc <= 0) return rc;

        BYTE b0 = (BYTE)ws_recv_buf[0];
        BYTE b1 = (BYTE)ws_recv_buf[1];
        
        int rsv1 = (b0 & 0x40) != 0;

        int opcode = b0 & 0x0F;
        int masked = (b1 & 0x80) != 0;
        unsigned long long payload_len = b1 & 0x7F;
        int hdr_len = 2;

        if (payload_len == 126) {
            if (ws_fill(4) != 1) return -1;
            payload_len = ((BYTE)ws_recv_buf[2] << 8) | (BYTE)ws_recv_buf[3];
            hdr_len = 4;
        } else if (payload_len == 127) {
            if (ws_fill(10) != 1) return -1;
            payload_len = 0;
            for (int i = 0; i < 8; i++)
                payload_len = (payload_len << 8) | (BYTE)ws_recv_buf[2 + i];
            hdr_len = 10;
        }

        if (masked) hdr_len += 4;
        int total = hdr_len + (int)payload_len;
        if (ws_fill(total) != 1) return -1;

        char *payload = ws_recv_buf + hdr_len;

        /* Unmask if needed */
        if (masked) {
            BYTE *mk = (BYTE *)(ws_recv_buf + hdr_len - 4);
            for (int i = 0; i < (int)payload_len; i++)
                payload[i] ^= mk[i & 3];
        }

        /* Handle frame BEFORE consuming from buffer (memmove destroys payload) */
        int result = 0;
        int done = 0;

        if (opcode == 0x9) {
            /* Ping → respond with pong echoing payload */
            BYTE pong_hdr[2] = {0x8A, 0x80 | (BYTE)payload_len};
            DWORD mk = 0;
            net_send((char *)pong_hdr, 2);
            net_send((char *)&mk, 4);
            if (payload_len > 0)
                net_send(payload, (int)payload_len);
        } else if (opcode == 0x8) {
            log_msg("WebSocket close frame received");
            result = -1;
            done = 1;
        } else if (opcode == 0x1 || opcode == 0x2) {
            if(rsv1) {
                static BYTE zbuf[WS_BUF_SIZE + 8];
                memcpy(zbuf, payload, (size_t)payload_len);
                memcpy(zbuf + payload_len, "\x00\x00\xff\xff\x03\x00", 6);
                unsigned int out_len = (unsigned int)(maxlen - 1);
                int rc = tinf_uncompress(out, &out_len, zbuf, 
                    (unsigned int)payload_len + 6);
                if(rc != TINF_OK) {
                    log_msg("deflate error %d (%d bytes in)", rc, (int)payload_len);
                    result = -1;
                } else {
                    out[out_len] = 0;
                    result = (int)out_len;
                    log_msg("deflate: %d -> %u bytes", (int)payload_len, out_len);
                }
            } else {
                int copy = ((int)payload_len < maxlen - 1) 
                    ? (int)payload_len : maxlen - 1;
                memcpy(out, payload, copy);
                out[copy] = 0;
                result = copy;
            }
            done = 1;
        }

        /* NOW consume this frame from buffer */
        int remaining = ws_recv_len - total;
        if (remaining > 0)
            memmove(ws_recv_buf, ws_recv_buf + total, remaining);
        ws_recv_len = remaining;

        if (done) {
            if (result > 0)
                log_msg("WS_FRAME opcode=%d hdr=%d payload=%d remaining=%d",
                        opcode, hdr_len, (int)payload_len, ws_recv_len);
            return result;
        }
        /* Ping handled, loop for next frame */
    }
}

static void ws_close(void) {
    if(ws_tls) { tls_close(); ws_tls = FALSE; }
    if (ws_sock != INVALID_SOCKET) {
        closesocket(ws_sock);
        ws_sock = INVALID_SOCKET;
    }
}

/* ========================================================================= */
/* AP Protocol                                                               */
/* ========================================================================= */

static char msg_buf[MSG_BUF_SIZE];

static BOOL ap_send_connect(void) {
    int len = snprintf(msg_buf, MSG_BUF_SIZE,
        "[{\"cmd\":\"Connect\","
        "\"game\":\"Ys I Chronicles\","
        "\"name\":\"%s\","
        "\"password\":\"%s\","
        "\"uuid\":\"%s-aphook\","
        "\"version\":{\"major\":0,\"minor\":6,\"build\":6,\"class\":\"Version\"},"
        "\"items_handling\":7,"
        "\"tags\":[\"AP\"],"
        "\"slot_data\":true}]",
        cfg_slot, cfg_password, cfg_slot);
    return ws_send_text(msg_buf, len);
}

static BOOL ap_send_say(const char *text) {
    char esc[CON_WIDTH * 2];
    size_t n = 0;
    for (; *text && n + 2 < sizeof(esc); text++) {
        if (*text == '"' || *text == '\\') esc[n++] = '\\';
        esc[n++] = *text;
    }
    esc[n] = 0;
    int len = snprintf(msg_buf, MSG_BUF_SIZE, 
        "[{\"cmd\":\"Say\",\"text\":\"%s\"}]", esc);
    return ws_send_text(msg_buf, len);
}

static void ap_send_deathlink(void) {
    cJSON *arr = cJSON_CreateArray(), *p = cJSON_CreateObject(), *data = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "cmd", "Bounce");
    cJSON *tags = cJSON_AddArrayToObject(p, "tags");
    cJSON_AddItemToArray(tags, cJSON_CreateString("DeathLink"));
    cJSON_AddNumberToObject(data, "time", (double)time(NULL));
    cJSON_AddStringToObject(data, "source", cfg_slot);
    cJSON_AddStringToObject(data, "cause", "They got him.");
    cJSON_AddItemToObject(p, "data", data);
    cJSON_AddItemToArray(arr, p);

    char *s = cJSON_PrintUnformatted(arr);
    if (s) { ws_send_text(s, (int)strlen(s)); cJSON_free(s); }
    cJSON_Delete(arr);
}

static BOOL ap_send_location_checks(DWORD *codes, int count) {
    if (count == 0) return TRUE;
    char *p = msg_buf;
    int rem = MSG_BUF_SIZE;
    int n = snprintf(p, rem, "[{\"cmd\":\"LocationChecks\",\"locations\":[");
    p += n; rem -= n;
    for (int i = 0; i < count; i++) {
        n = snprintf(p, rem, "%s%lu", i > 0 ? "," : "", codes[i]);
        p += n; rem -= n;
    }
    n = snprintf(p, rem, "]}]");
    p += n;
    return ws_send_text(msg_buf, (int)(p - msg_buf));
}

static BOOL ap_send_goal_complete(void) {
    int len = snprintf(msg_buf, MSG_BUF_SIZE,
        "[{\"cmd\":\"StatusUpdate\",\"status\":30}]");
    return ws_send_text(msg_buf, len);
}

static long long cj_num(cJSON *obj, const char *key, long long def) {
    cJSON *v = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsNumber(v)) return (long long)v->valuedouble;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    return def;
}

static void ap_handle_connected(cJSON *pkt) {
    ap_slot = (int)cj_num(pkt, "slot", ap_slot);

    cJSON *sd = cJSON_GetObjectItem(pkt, "slot_data");
    ap_goal = (int)cj_num(sd, "goal", ap_goal);
    ap_deathlink = cj_num(sd, "death_link", 0) != 0;

    num_tower_items = 0;
    cJSON *t;
    cJSON_ArrayForEach(t, cJSON_GetObjectItem(sd, "tower_items_in_overworld")) {
        if (cJSON_IsNumber(t) && num_tower_items < MAX_TOWER_ITEMS)
            tower_items[num_tower_items++] = (int)t->valuedouble;
    }

    int count = 0;
    cJSON *c;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(pkt, "checked_locations")) {
        if(!cJSON_IsNumber(c)) continue;
        DWORD code = (DWORD)(long long)c->valuedouble;
        for (int i = 0; i < (int)NUM_LOCATIONS; i++)
            if(g_locations[i].ap_loc_code == code) g_locations[i].checked = TRUE;
        for (int i = 0; i < (int)NUM_SHOP_LOCS; i++)
            if(g_shop_locs[i].ap_loc_code == code) shop_checked[i] = TRUE;
        count++;
    }
    log_msg(" %d locations already checked", count);

    cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(pkt, "players")) {
        int s = (int)cj_num(p, "slot", -1);
        const char *alias = cJSON_GetStringValue(cJSON_GetObjectItem(p, "alias"));
        if (alias && s >= 0 && s < MAX_PLAYERS)
            snprintf(player_names[s], sizeof(player_names[s]), "%s", alias);
    }

    ap_connected = TRUE;
    ap_connected_once = TRUE;
    con_printf("#0AConnected as %s", cfg_slot);

    if(ap_deathlink) {
        const char *upd = "[{\"cmd\":\"ConnectUpdate\",\"tags\":[\"AP\",\"DeathLink\"]}]";
        ws_send_text(upd, (int)strlen(upd));
        con_print("#28DeathLink on");
    }

    log_msg("Connected! slot=%d goal=%d tower_items=%d deathlink=%d",
        ap_slot, ap_goal, num_tower_items, (int)ap_deathlink);
}

static void ap_handle_received_items(const char *obj) {
    const char *v = json_find(obj, "index");
    int start_index = v ? (int)json_read_int(v) : 0;

    const char *items = json_find(obj, "items");
    if (!items) return;

    int idx = start_index;
    const char *elem = json_array_first(items);
    while (elem) {
        if (idx >= ap_received_index) {
            const char *item_code_v = json_find(elem, "item");
            if (item_code_v) {
                unsigned int ap_code = (unsigned int)json_read_uint(item_code_v);
                int game_id = ap_code_to_game_id(ap_code);

                EnterCriticalSection(&item_cs);
                if (item_queue_count < MAX_ITEM_QUEUE && game_id >= 0) {
                    item_queue[item_queue_count].index = idx;
                    item_queue[item_queue_count].game_id = game_id;
                    item_queue_count++;
                }
                LeaveCriticalSection(&item_cs);
            }
            ap_received_index = idx + 1;
        }
        idx++;
        elem = json_array_next(elem);
    }
}

static void ap_handle_room_update(const char *obj) {
    const char *cl = json_find(obj, "checked_locations");
    if (cl) {
        unsigned int arr[MAX_CHECKED];
        int count = json_read_int_array(cl, arr, MAX_CHECKED);
        for (int c = 0; c < count; c++) {
            for (int i = 0; i < (int)NUM_LOCATIONS; i++) {
                if (g_locations[i].ap_loc_code == arr[c])
                    g_locations[i].checked = TRUE;
            }
        }
    }
}

static void con_append(char *dst, size_t cap, const char *src) {
    size_t n = strlen(dst);
    for (; *src && n + 2 < cap; src++) {
        unsigned char u = (unsigned char)*src;
        if(u == (unsigned char)COL_MARK && src[1]) {
            if (n + 4 >= cap) break;
            n += snprintf(dst + n, cap - n, "#%02X", (unsigned char)src[1]);
            src++;
            continue;
        }
        if(u == 0x1B && src[1] == '[') {
            src += 2;
            while (*src && !((*src >= 'A' && *src <= 'Z') || (*src >= 'a'
                && *src <= 'z'))) src++;
            if(!*src) break;
            continue;
        }
        if(u >= 0x80 && u < 0xC0) continue;
        if(u >= 0xC0) { dst[n++] = '?'; continue; }
        if(u < 32) continue;

        if(*src == '#' || *src == '<' || *src == '>' || *src == '$')
            dst[n++] = *src;
        dst[n++] = *src;
    }
    dst[n] = 0;
}

static void con_print_wrapped(const char *s, BOOL toast) {
    unsigned char col = COL_TEXT;
    while (*s) {
        size_t i = 0, vis = 0, cut = 0;
        unsigned char c = col, col_at_cut = col;
        while(s[i] && vis < CON_WRAP) {
            if(s[i] == COL_MARK && s[i + 1]) { c = (unsigned char)s[i+1]; i += 2; continue; }
            if(s[i] == ' ') { cut = i; col_at_cut = c; }
            i++; vis++;
        }
        if(!s[i] || cut == 0) { cut = i; col_at_cut = c; }

        char raw[CON_ROW], esc[CON_ROW] = "";
        if (cut > sizeof(raw) - 3) cut = sizeof(raw) - 3;
        raw[0] = COL_MARK; raw[1] = (char)col;
        memcpy(raw + 2, s, cut);
        raw[cut + 2] = 0;
        con_append(esc, sizeof(esc), raw);
        con_print_ex(esc, toast);

        col = col_at_cut;
        s += cut;
        while (*s == ' ') s++;
    }
}

static void str_append(char *dst, size_t cap, const char *src) {
    size_t n = strlen(dst);
    snprintf(dst + n, cap - n, "%s", src);
}

static void str_append_col(char *dst, size_t cap, unsigned char col, const char *text){
    char m[3] = { COL_MARK, (char)col, 0 };
    char back[3] = { COL_MARK, (char)COL_TEXT, 0 };
    str_append(dst, cap, m);
    str_append(dst, cap, text);
    str_append(dst, cap, back);
}

static void ap_handle_print(cJSON *pkt) {
    char line[512] = "";
    cJSON *e;
    cJSON_ArrayForEach(e, cJSON_GetObjectItem(pkt, "data")) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(e, "text"));
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(e, "type"));
        if(!text) continue;
        if(!type) type = "";

        if(strcmp(type, "player_id") == 0) {
            int s = atoi(text);
            if(s >= 0 && s < MAX_PLAYERS && player_names[s][0])
                text = player_names[s];
            str_append_col(line, sizeof(line), COL_PLAYER, text);
        } else if(strcmp(type, "item_id") == 0) {
            const char *nm = names_find(&item_names, strtoll(text, NULL, 10));
            str_append_col(line, sizeof(line), COL_ITEM, nm ? nm : text);
        } else if (strcmp(type, "location_id") == 0) {
            const char *nm = names_find(&loc_names, strtoll(text, NULL, 10));
            str_append_col(line, sizeof(line), COL_LOC, nm ? nm : text);
        } else if (strcmp(type, "hint_status") == 0) {
            int st = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(e, "hint_status"));
            unsigned char col = COL_TEXT;
            if(st == 40) col = COL_FOUND;
            else if (st == 30) col = COL_PRIORITY;
            else if (st == 20) col = COL_AVOID;
            str_append_col(line, sizeof(line), col, text);
        } else {
            str_append(line, sizeof(line), text);
        }
    }
    if(!line[0]) return;
    log_msg("[AP] %s", line);

    const char *ptype = cJSON_GetStringValue(cJSON_GetObjectItem(pkt, "type"));
    cJSON *from = cJSON_GetObjectItem(pkt, "slot");
    BOOL own_chat = ptype && strcmp(ptype, "Chat") == 0
        && cJSON_IsNumber(from) && (int)from->valuedouble == ap_slot;
    con_print_wrapped(line, !own_chat);
}

static void ap_request_datapackage(const char *roominfo) {
    if(item_names.count) return;
    const char *gv = json_find(roominfo, "games");
    for (const char *g = json_array_first(gv); g; g = json_array_next(g)) {
        char game[96];
        json_read_str(g, game, sizeof(game));
        int len = snprintf(msg_buf, MSG_BUF_SIZE,
            "[{\"cmd\":\"GetDataPackage\",\"games\":[\"%s\"]}]", game);
        ws_send_text(msg_buf, len);
        log_msg("requested datapackage: %s", game);
    }
}

/* Process one AP packet (JSON object) */
static void ap_handle_packet(cJSON *pkt) {
    const char *cmd = cJSON_GetStringValue(cJSON_GetObjectItem(pkt, "cmd"));
    if (!cmd) return;
    log_msg("PACKET cmd='%s'", cmd);

    char *obj = cJSON_PrintUnformatted(pkt);
    if (!obj) return;

    if (strcmp(cmd, "RoomInfo") == 0) {
        log_msg("RoomInfo received, sending Connect...");
        ap_request_datapackage(obj);
        ap_send_connect();
    }
    else if (strcmp(cmd, "Connected") == 0) {
        ap_handle_connected(pkt);
    }
    else if (strcmp(cmd, "ReceivedItems") == 0) {
        ap_handle_received_items(obj);
    }
    else if (strcmp(cmd, "RoomUpdate") == 0) {
        ap_handle_room_update(obj);
    }
    else if (strcmp(cmd, "PrintJSON") == 0) {
        ap_handle_print(pkt);
    }
    else if (strcmp(cmd, "ConnectionRefused") == 0) {
        char err[48] = "unknown";
        const char *ev = json_find(obj, "errors");
        const char *e0 = ev ? json_array_first(ev) : NULL;
        if (e0) json_read_str(e0, err, sizeof(err));
        con_printf("#0CRefused: %s", err);
        con_mode = CON_SLOT;
        InterlockedExchange(&connect_requested, 0);
    }
    else if (strcmp(cmd, "DataPackage") == 0) {
        cJSON *games = cJSON_GetObjectItem(cJSON_GetObjectItem(pkt, "data"), "games");
        cJSON *g;
        cJSON_ArrayForEach(g, games) {
            names_load(&item_names, cJSON_GetObjectItem(g, "item_name_to_id"));
            names_load(&loc_names, cJSON_GetObjectItem(g, "location_name_to_id"));
            log_msg("datapackage %s: %d items, %d locations total",
                g->string, item_names.count, loc_names.count);
        }
    }
    else if (strcmp(cmd, "Bounced") == 0) {
        BOOL is_dl = FALSE;
        cJSON *t;
        cJSON_ArrayForEach(t, cJSON_GetObjectItem(pkt, "tags"))
            if(cJSON_IsString(t) && strcmp(t->valuestring, "DeathLink") == 0) is_dl = TRUE;
        
        cJSON *data = cJSON_GetObjectItem(pkt, "data");
        const char *src = cJSON_GetStringValue(cJSON_GetObjectItem(data, "source"));
        const char *cause = cJSON_GetStringValue(cJSON_GetObjectItem(data, "cause"));

        if(is_dl && ap_deathlink && src && strcmp(src, cfg_slot) != 0 ) {
            char line[256];
            snprintf(line, sizeof(line), "%s died%s%s", src, cause ? ": " : "", cause ? cause : "");
            con_print_wrapped(line, TRUE);
            InterlockedExchange(&death_in, 1);
        }
    }
    cJSON_free(obj);
}

/* Process a received WebSocket message (JSON array of packets) */
static void ap_process_message(const char *msg) {
    cJSON *root = cJSON_Parse(msg);
    if(!cJSON_IsArray(root)) {
        log_msg("MSG not a JSON array: %.80s", msg);
        cJSON_Delete(root);
        return;
    }
    int n = 0;
    cJSON *pkt;
    cJSON_ArrayForEach(pkt, root) {
        if (cJSON_IsObject(pkt)) ap_handle_packet(pkt);
        n++;
    }
    log_msg("MSG parsed %d packets", n);
    cJSON_Delete(root);
}

/* ========================================================================= */
/* Config Loading                                                            */
/* ========================================================================= */

static BOOL load_config(void) {
    FILE *f = fopen(g_config_path, "r");
    if (!f) return FALSE;

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strchr(line, '\n'); if (nl) *nl = 0;
        nl = strchr(line, '\r'); if (nl) *nl = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *val = eq + 1;

        if (strcmp(key, "server") == 0) {
            parse_server(val);
        }
        else if (strcmp(key, "slot") == 0)
            strncpy(cfg_slot, val, sizeof(cfg_slot) - 1);
        else if (strcmp(key, "password") == 0)
            strncpy(cfg_password, val, sizeof(cfg_password) - 1);
    }
    fclose(f);
    log_msg("config: server=%s:%d slot=%s", cfg_host, cfg_port, cfg_slot);
    return TRUE;
}

/* ========================================================================= */
/* Monitor Thread — game interaction (hooks, flags, items, tower)            */
/* ========================================================================= */

static void init_location_flags(void) {
    int nonzero = 0;
    int sent = 0;
    for (int i = 0; i < (int)NUM_LOCATIONS; i++) {
        volatile DWORD *ptr = (volatile DWORD *)(uintptr_t)g_locations[i].flag_addr;
        DWORD val = *ptr;
        g_locations[i].prev_value = val;
        if (val != 0) {
            nonzero++;
            /* If flag is set but not yet checked on server, send it now */
            if (!g_locations[i].checked) {
                g_locations[i].checked = TRUE;
                EnterCriticalSection(&loc_cs);
                if (num_pending_locs < MAX_CHECKED)
                    pending_locs[num_pending_locs++] = g_locations[i].ap_loc_code;
                LeaveCriticalSection(&loc_cs);
                sent++;
            }
        }
    }
    log_msg("init_location_flags: %d/%d already non-zero, %d new checks queued",
            nonzero, (int)NUM_LOCATIONS, sent);
}

static void poll_location_flags(void) {
    for (int i = 0; i < (int)NUM_LOCATIONS; i++) {
        if (g_locations[i].checked) continue;

        volatile DWORD *ptr = (volatile DWORD *)(uintptr_t)g_locations[i].flag_addr;
        DWORD value = *ptr;
        BOOL fired = FALSE;

        if (g_locations[i].reverse) {
            if (value == 0 && g_locations[i].prev_value != 0) fired = TRUE;
        } else {
            if (value != 0 && g_locations[i].prev_value == 0) fired = TRUE;
        }
        g_locations[i].prev_value = value;

        if (fired) {
            g_locations[i].checked = TRUE;
            log_msg("LOCATION 0x%08X -> ap_code=%u",
                    g_locations[i].flag_addr, g_locations[i].ap_loc_code);

            EnterCriticalSection(&loc_cs);
            if (num_pending_locs < MAX_CHECKED)
                pending_locs[num_pending_locs++] = g_locations[i].ap_loc_code;
            LeaveCriticalSection(&loc_cs);
        }
    }
}

static void process_item_queue(void) {
    EnterCriticalSection(&item_cs);
    for (int i = 0; i < item_queue_count; i++) {
        ap_give(item_queue[i].game_id);
    }
    item_queue_count = 0;
    LeaveCriticalSection(&item_cs);
}

static void suppress_unauthorized(void) {
    for (int i = 0; i < ITEM_COUNT; i++) {
        if (arr1[i] != 0 && !permitted[i]) {
            arr2[i] = 0;
            arr1[i] = 0;
            log_msg("SUPPRESS game_id=%d", i);
        }
    }
}

static void guard_tower_entry(void) {
    if (num_tower_items == 0) return;
    volatile DWORD *g1 = (volatile DWORD *)GOBAN_FLAG_1;
    volatile DWORD *g2 = (volatile DWORD *)GOBAN_FLAG_2;
    volatile DWORD *g3 = (volatile DWORD *)GOBAN_FLAG_3;
    if (*g1 == 0 && *g2 == 0 && *g3 == 0) return;

    for (int i = 0; i < num_tower_items; i++) {
        int gid = tower_items[i];
        if (gid >= 0 && gid < ITEM_COUNT && arr1[gid] == 0) {
            *g1 = 0; *g2 = 0; *g3 = 0;
            log_msg("TOWER BLOCKED");
            return;
        }
    }
}

static BOOL check_goal(void) {
    /* TODO: Dark Fact flag 0x531A98 is non-zero at game start.
     * Need to verify correct address. Disabled until fixed. */
    return FALSE;
#if 0
    if (ap_goal == 0) {
        /* Dark Fact defeated */
        volatile DWORD *df = (volatile DWORD *)0x531A98;
        return *df != 0;
    } else if (ap_goal == 1) {
        /* All Books + Dark Fact */
        volatile DWORD *df = (volatile DWORD *)0x531A98;
        if (*df == 0) return FALSE;
        for (int i = 20; i <= 25; i++)
            if (arr1[i] == 0) return FALSE;
        return TRUE;
    } else if (ap_goal == 2) {
        /* All bosses */
        DWORD boss_flags[] = {0x531950, 0x531958, 0x531AC0, 0x531968,
                              0x531978, 0x531ACC, 0x531A98};
        for (int i = 0; i < 7; i++)
            if (*(volatile DWORD *)(uintptr_t)boss_flags[i] == 0) return FALSE;
        return TRUE;
    }
    return FALSE;
#endif
}

static DWORD WINAPI monitor_thread(LPVOID param) {
    (void)param;
    volatile DWORD *in_game = (volatile DWORD *)IN_GAME_ADDR;

    /* Wait for AP connection */
    while (!ap_connected) Sleep(100);

    /* Wait for player to be in-game */
    log_msg("waiting for in-game...");
    while (*in_game != 1) Sleep(100);

    /* Install hook first (sets up call_original trampoline) */
    if (!install_hook()) {
        log_msg("FATAL: hook install failed");
        return 1;
    }

    /* AP server is source of truth — give received items before activating suppression */
    process_item_queue();

    /* Snapshot flags and send any the server hasn't seen */
    init_location_flags();

    InterlockedExchange(&hook_active, 1);
    log_msg("monitor active — hook, flags, tower guard");

    /* Debug give file path */
    char give_path[MAX_PATH];
    snprintf(give_path, MAX_PATH, "%sap_give.txt", g_base_dir);

    DWORD prev_in_game = 1; /* we entered the loop already in-game */

    volatile DWORD *hp = (volatile DWORD *)HP_ADDR;
    DWORD last_hp = *hp;

    while (1) {
        DWORD cur_in_game = *in_game;

        /* Detect save load (in_game transitions 0→1) */
        if (cur_in_game == 1 && prev_in_game == 0) {
            log_msg("save loaded — re-syncing AP state");
            last_hp = *hp;
            /* Re-give all permitted items (AP is source of truth) */
            for (int i = 0; i < ITEM_COUNT; i++) {
                if (permitted[i])
                    ap_give(i);
            }
            /* Re-snapshot location flags */
            init_location_flags();
        }
        prev_in_game = cur_in_game;

        if (cur_in_game == 1) {
            process_item_queue();
            poll_location_flags();
            suppress_unauthorized();
            guard_tower_entry();

            if (ap_deathlink) {
                DWORD cur_hp = *hp;

                if(InterlockedExchange(&death_in, 0) && cur_hp > 0) {
                    death_from_link = TRUE;
                    *hp = 0;
                    log_msg("DeathLink: set HP %lu -> 0", (unsigned long)cur_hp);
                    cur_hp = 0;
                }

                if(last_hp > 0 && cur_hp == 0) {
                    if(death_from_link) death_from_link = FALSE;
                    else {
                        InterlockedExchange(&death_out, 1);
                        con_print("#28DeathLink sent.");
                    }
                }
                last_hp = cur_hp;
            }

            /* Check for debug give file */
            FILE *gf = fopen(give_path, "r");
            if (gf) {
                char line[32];
                while (fgets(line, sizeof(line), gf)) {
                    int gid = atoi(line);
                    if (gid >= 0 && gid < ITEM_COUNT)
                        ap_give(gid);
                }
                fclose(gf);
                DeleteFileA(give_path);
            }

            if (!ap_goal_complete && check_goal()) {
                ap_goal_complete = TRUE;
                log_msg("GOAL COMPLETE!");
                /* Queue a goal status update */
                EnterCriticalSection(&loc_cs);
                pending_locs[num_pending_locs++] = 0; /* sentinel: 0 = goal */
                LeaveCriticalSection(&loc_cs);
            }
        }
        Sleep(POLL_MS);
    }
    return 0;
}

/* ========================================================================= */
/* Network Thread — WebSocket + AP protocol                                  */
/* ========================================================================= */

static DWORD WINAPI network_thread(LPVOID param) {
    (void)param;

    log_msg("network thread started, waiting for config...");
    load_config();

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    int retry_delay = 1000;
    char *recv_buf = (char *)malloc(WS_MSG_SIZE);

    while (1) {
        while (!connect_requested) Sleep(100);
        log_msg("connecting to %s:%d...", cfg_host, cfg_port);

        BOOL ok;
        if(cfg_scheme == SCHEME_WS)
            ok = ws_connect(cfg_host, cfg_port, FALSE);
        else {
            ok = ws_connect(cfg_host, cfg_port, TRUE);
            if (!ok && cfg_scheme == SCHEME_AUTO)
                ok = ws_connect(cfg_host, cfg_port, FALSE);
        }
        if (ok && cfg_scheme == SCHEME_AUTO)
            cfg_scheme = ws_tls ? SCHEME_WSS : SCHEME_WS;

        if (!ok) {
            log_msg("connection failed, retrying in %dms...", retry_delay);
            if(!ap_connected_once) {
                con_printf("#0CCan't reach %s:%d", cfg_host, cfg_port);
                con_mode = CON_HOST;
                InterlockedExchange(&connect_requested, 0);
                continue;
            }
            for (int t = 0; t < retry_delay && connect_requested; t += 100)
                Sleep(100);
            if (retry_delay < 8000) retry_delay *= 2;
            continue;
        }
        retry_delay = 1000;

        /* Set socket timeout for recv so we can periodically send */
        int timeout_ms = 100;
        setsockopt(ws_sock, SOL_SOCKET, SO_RCVTIMEO,
                   (char *)&timeout_ms, sizeof(timeout_ms));

        while (1) {
            if(!connect_requested) break;
            /* Try to receive a message */
            int len = ws_recv_text(recv_buf, WS_MSG_SIZE - 1);
            if (len > 0) {
                recv_buf[len] = 0;
                ap_process_message(recv_buf);
            } else if (len < 0) {
                log_msg("WebSocket recv error, disconnecting");
                break;
            }
            /* len == 0 means timeout, which is fine — just check sends */

            /* Send pending location checks */
            EnterCriticalSection(&loc_cs);
            if (num_pending_locs > 0) {
                /* Check for goal sentinel */
                BOOL send_goal = FALSE;
                DWORD real_locs[MAX_CHECKED];
                int real_count = 0;
                for (int i = 0; i < num_pending_locs; i++) {
                    if (pending_locs[i] == 0)
                        send_goal = TRUE;
                    else
                        real_locs[real_count++] = pending_locs[i];
                }
                num_pending_locs = 0;
                LeaveCriticalSection(&loc_cs);

                if (real_count > 0) {
                    ap_send_location_checks(real_locs, real_count);
                    log_msg("sent %d location checks", real_count);
                }
                if (send_goal) {
                    ap_send_goal_complete();
                    log_msg("sent goal complete!");
                }
            } else {
                LeaveCriticalSection(&loc_cs);
            }
            char say[CON_WIDTH] = "";
            EnterCriticalSection(&con_cs);
            if (say_pending[0]) {
                snprintf(say, sizeof(say), "%s", say_pending);
                say_pending[0] = 0;
            }
            LeaveCriticalSection(&con_cs);
            if(say[0]) ap_send_say(say);

            if(InterlockedExchange(&death_out, 0)) {
                ap_send_deathlink();
                log_msg("sent DeathLink");
            }
        }

        /* Disconnected — cleanup and retry */
        ws_close();
        ap_connected = FALSE;
        log_msg("disconnected, retrying...");
        for (int t = 0; t < retry_delay && connect_requested; t += 100)
            Sleep(100);
    }

    free(recv_buf);
    return 0;
}

/* ========================================================================= */
/* DLL Entry Point                                                           */
/* ========================================================================= */

BOOL WINAPI DllMain(HINSTANCE hInst, DWORD reason, LPVOID reserved) {
    (void)reserved;

    if (reason == DLL_PROCESS_ATTACH) {
        /* Resolve base directory from DLL location */
        GetModuleFileNameA(hInst, g_base_dir, MAX_PATH);
        char *last_slash = strrchr(g_base_dir, '\\');
        if (last_slash) *(last_slash + 1) = '\0';
        else lstrcpyA(g_base_dir, ".\\");

        snprintf(g_log_path, MAX_PATH, "%saphook.log", g_base_dir);
        snprintf(g_config_path, MAX_PATH, "%sap_connect.txt", g_base_dir);

        g_log = fopen(g_log_path, "a");
        log_msg("aphook.dll loaded — full AP client");
        log_msg("base dir: %s", g_base_dir);

        InitializeCriticalSection(&loc_cs);
        InitializeCriticalSection(&item_cs);
        InitializeCriticalSection(&con_cs);
        memset((void *)permitted, 0, sizeof(permitted));

        install_render_hook();

        patch_iat_slot(IAT_GETKEYSTATE, "GetKeyState", (void *)my_GetKeyState, (void **)&real_GetKeyState);
        patch_iat_slot(IAT_GETASYNCKEYSTATE, "GetAsyncKeyState", (void *)my_GetAsyncKeyState, (void **)&real_GetAsyncKeyState);

        CreateThread(NULL, 0, network_thread, NULL, 0, NULL);
        CreateThread(NULL, 0, monitor_thread, NULL, 0, NULL);
        CreateThread(NULL, 0, console_thread, NULL, 0, NULL);
    }

    return TRUE;
}
