// FBNeo WASM burner
// Provides the platform layer for FBNeo compiled to WebAssembly.

#include <emscripten.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Include burn core directly (not burner.h, which pulls SDL/platform headers).
// tchar.h must come first since burn.h uses TCHAR without including it.
#include "tchar.h"
#include "burn.h"
#include "state.h"
#include "unzip.h"
#include "sh2_intf.h"
#include "neogeo.h"

// ── Stubs for symbols defined in platform burner code ────────────────────────
// burn.cpp conditionally extern-declares these; we must define them here.

// MovieExtInfo — same layout as in burn.cpp (year,month,day,dayofweek,hour,minute,second)
struct MovieExtInfo_fw { uint32_t year, month; uint16_t day, dayofweek; uint32_t hour, minute, second; };
struct MovieExtInfo_fw MovieInfo = {};

INT32 is_netgame_or_recording() { return 0; }

INT32 nInputIntfMouseDivider = 1;

// These are data-ROM descriptors used by some Atari/misc drivers; null is safe for CPS.
RomDataInfo*  pRDI         = nullptr;
BurnRomInfo*  pDataRomDesc = nullptr;

// IPS patching — disabled; array sized per burn.h enum (SND2_ROM = 10, so +1 = 11).
bool     bDoIpsPatch          = false;
UINT32   nIpsDrvDefine        = 0;
UINT32   nIpsMemExpLen[11]    = {};

// Video reinit callbacks — no-ops for WASM (no window to resize).
void Reinitialise()      {}
void ReinitialiseVideo() {}

// ── CD emulation stubs (NeoGeo CD — we don't support it) ─────────────────────
#include "cd_interface.h"
CDEmuStatusValue CDEmuStatus = idle;
INT32  CDEmuStop()                                { return 0; }
INT32  CDEmuPlay(UINT8, UINT8, UINT8)             { return 0; }
UINT8* CDEmuReadTOC(INT32)                        { return nullptr; }
UINT8* CDEmuReadQChannel()                        { return nullptr; }
INT32  CDEmuGetSoundBuffer(INT16*, INT32)          { return 0; }
INT32  CDEmuScan(INT32, INT32*)                   { return 0; }
void   NeoCDInfo_Exit()                           {}
INT32  CDEmuLoadSector(INT32, char*)              { return 0; }

// ── LowPass2 stub (used by non-CPS pre/post-90s drivers; never called for CPS) ─
#include "lowpass2.h"
LowPass2::LowPass2(double, double, double, double, double, double, double) {}
void LowPass2::Filter(INT16*, INT32)     {}
void LowPass2::FilterMono(INT16*, INT32) {}

// ── IPS patches — disabled ────────────────────────────────────────────────────
void IpsApplyPatches(UINT8*, char*, UINT32, bool) {}

// ── TCHAR/zip helpers used by samples.cpp ─────────────────────────────────────
// Since TCHAR = char in non-Unicode mode, TCHARToANSI is a passthrough copy.
char* TCHARToANSI(const TCHAR* in, char* out, int sz) {
    if (!out) { static char buf[512]; out = buf; sz = sizeof(buf); }
    strncpy(out, in, sz - 1);
    out[sz - 1] = '\0';
    return out;
}

// ZipLoadOneFile — loads a named file from a zip into a malloc'd buffer.
// Used by samples.cpp; returns non-zero (error) since we don't support samples.
INT32 ZipLoadOneFile(char*, const char*, void**, INT32*) { return 1; }

// ── Path variables expected by burn drivers ───────────────────────────────────
// CPS2/CPS3 games don't use most of these, but they must be defined.
TCHAR szAppHiscorePath[MAX_PATH] = _T("/hiscores/");
TCHAR szAppSamplesPath[MAX_PATH] = _T("/samples/");
TCHAR szAppHDDPath[MAX_PATH]     = _T("/hdd/");
TCHAR szAppBlendPath[MAX_PATH]   = _T("/blend/");
TCHAR szAppEEPROMPath[MAX_PATH]  = _T("/eeprom/");

// ── Framebuffer ───────────────────────────────────────────────────────────────
// Drivers render into s_fb16 (RGB565, 2 bytes/pixel — universally supported,
// and required by CPS3 which hardcodes UINT16* writes). We then expand to
// s_framebuf (RGBA8) once per frame for the canvas ImageData.
static uint16_t* s_fb16     = nullptr;
static uint8_t*  s_framebuf = nullptr;
static int32_t   s_fb_w     = 0;
static int32_t   s_fb_h     = 0;

// ── Audio ─────────────────────────────────────────────────────────────────────
static int16_t* s_audiobuf  = nullptr;

// ── ROM zip path on the Emscripten virtual FS ─────────────────────────────────
static char s_zip_path[512]      = "";  // game zip
static char s_bios_zip_path[512] = "";  // optional BIOS zip (e.g. neogeo.zip)

struct LoaderRomPatch {
    const char* driver_name;
    const char* rom_name;
    UINT32 original_crc;
    UINT32 patched_crc;
    UINT32 offset;
    UINT8 bytes[8];
    INT32 length;
    const char* label;
};

static const LoaderRomPatch k_loader_rom_patches[] = {
    // Super Street Fighter II Turbo region difficulty fix.
    // Source: cheats/ssf2t ssf2tu difficulty fix/*.ips.
    // These are encrypted CPS2 program ROM bytes; after CPS2 decryption they
    // correspond to the MAME cheat maincpu.ow@00584A=601E.
    { "ssf2t",  "sfxe.03c", 0x2fa1f396, 0x2b8989d5, 0x00584a, { 0x60, 0x3d }, 2, "ssf2t-difficulty-fix" },
    { "ssf2tu", "sfxu.03e", 0xd6ff689e, 0x3207daa4, 0x00584a, { 0xd4, 0x00 }, 2, "ssf2tu-difficulty-fix" },
};

static void apply_loader_rom_patches(const char* rom_filename,
                                     UINT32 loaded_crc,
                                     UINT8* dest,
                                     INT32 length) {
    if (!rom_filename || !dest || length <= 0) return;
    const char* driver_name = BurnDrvGetTextA(DRV_NAME);
    if (!driver_name) return;

    for (UINT32 i = 0; i < sizeof(k_loader_rom_patches) / sizeof(k_loader_rom_patches[0]); i++) {
        const LoaderRomPatch& patch = k_loader_rom_patches[i];
        if (strcmp(driver_name, patch.driver_name) || strcmp(rom_filename, patch.rom_name)) continue;

        if (loaded_crc == patch.patched_crc) {
            printf("[fw] loader ROM patch already present: %s (%s CRC %08X)\n",
                   patch.label, rom_filename, loaded_crc);
            return;
        }

        if (loaded_crc != patch.original_crc) {
            printf("[fw] loader ROM patch skipped: %s (%s unsupported CRC %08X)\n",
                   patch.label, rom_filename, loaded_crc);
            return;
        }

        if (patch.offset + patch.length > (UINT32)length) {
            printf("[fw] loader ROM patch skipped: %s (%s too short: %d bytes)\n",
                   patch.label, rom_filename, length);
            return;
        }

        memcpy(dest + patch.offset, patch.bytes, patch.length);
        printf("[fw] loader ROM patch applied: %s (%s CRC %08X -> %08X)\n",
               patch.label, rom_filename, loaded_crc, patch.patched_crc);
        return;
    }
}

// Try to read `rom_filename` (or matching CRC) out of `zip_path`; on success
// fills `dest` (up to ri.nLen) and writes byte count to `*pnWrote`. Returns
// true if the rom was found in this archive.
static bool try_load_from_zip(const char* zip_path,
                              const char* rom_filename,
                              const struct BurnRomInfo& ri,
                              UINT8* dest, INT32* pnWrote,
                              UINT32* pLoadedCrc) {
    if (!zip_path[0]) return false;
    if (pLoadedCrc) *pLoadedCrc = 0;
    unzFile zf = unzOpen(zip_path);
    if (!zf) return false;
    bool found = false;
    if (rom_filename && unzLocateFile(zf, rom_filename, 2) == UNZ_OK) {
        found = true;
    } else if (unzGoToFirstFile(zf) == UNZ_OK) {
        do {
            unz_file_info fi = {};
            unzGetCurrentFileInfo(zf, &fi, nullptr, 0, nullptr, 0, nullptr, 0);
            if (fi.crc == ri.nCrc) { found = true; break; }
        } while (unzGoToNextFile(zf) == UNZ_OK);
    }
    if (found) {
        unz_file_info fi = {};
        unzGetCurrentFileInfo(zf, &fi, nullptr, 0, nullptr, 0, nullptr, 0);
        int32_t len = (int32_t)fi.uncompressed_size;
        if (len > ri.nLen) len = ri.nLen;
        if (unzOpenCurrentFile(zf) == UNZ_OK) {
            int read = unzReadCurrentFile(zf, dest, len);
            unzCloseCurrentFile(zf);
            if (read >= 0) {
                *pnWrote = read;
                if (pLoadedCrc) *pLoadedCrc = (UINT32)fi.crc;
                unzClose(zf);
                return true;
            }
        }
    }
    unzClose(zf);
    return false;
}

// ── Color conversion: RGB565 (nBurnBpp=2) ────────────────────────────────────
static UINT32 highcol_rgb565(INT32 r, INT32 g, INT32 b, INT32 /*i*/) {
    return ((uint32_t)(r & 0xF8) << 8) | ((uint32_t)(g & 0xFC) << 3) | ((uint32_t)(b & 0xF8) >> 3);
}

// ── ROM loader ────────────────────────────────────────────────────────────────
// Called by BurnDrvInit() for every ROM file the driver needs. Searches the
// game zip first, then the optional BIOS zip (e.g. neogeo.zip for NeoGeo
// games — the official MVS BIOS files live there, not in the game zip).
static INT32 ext_load_rom(UINT8* dest, INT32* pnWrote, INT32 i) {
    *pnWrote = 0;
    struct BurnRomInfo ri = {};
    if (BurnDrvGetRomInfo(&ri, i) != 0 || ri.nType == 0)
        return 0; // empty / optional slot — not an error
    char* rom_filename = nullptr;
    BurnDrvGetRomName(&rom_filename, i, 0);

    UINT32 loaded_crc = 0;
    if (try_load_from_zip(s_zip_path, rom_filename, ri, dest, pnWrote, &loaded_crc)) {
        apply_loader_rom_patches(rom_filename, loaded_crc, dest, *pnWrote);
        return 0;
    }
    if (try_load_from_zip(s_bios_zip_path, rom_filename, ri, dest, pnWrote, &loaded_crc)) {
        apply_loader_rom_patches(rom_filename, loaded_crc, dest, *pnWrote);
        return 0;
    }

    if (rom_filename)
        printf("[fw] ROM not found in zip: %s (CRC %08X)\n", rom_filename, ri.nCrc);
    return 1;
}

// ── Input mapping ─────────────────────────────────────────────────────────────
// Bit layout for the uint32 passed from JS per player:
//   0=Up 1=Down 2=Left 3=Right 4-9=Buttons1-6 10=Start 11=Coin
// P1-only extras (for arcade cabinet-level buttons):
//   12=Diagnostic/Test (F2) 13=Service 14=Reset 15=NeoGeo Setting Mode DIP
struct PlayerPtrs {
    UINT8* up; UINT8* dn; UINT8* lt; UINT8* rt;
    UINT8* btn[6];
    UINT8* start; UINT8* coin;
};
static PlayerPtrs s_players[2] = {};
static UINT8* s_diag    = nullptr;
static UINT8* s_service = nullptr;
static UINT8* s_reset   = nullptr;
static UINT8* s_neogeo_setting_dip = nullptr;

static void map_inputs() {
    memset(s_players, 0, sizeof(s_players));
    s_diag = s_service = s_reset = s_neogeo_setting_dip = nullptr;
    struct BurnInputInfo ii = {};
    for (UINT32 j = 0; BurnDrvGetInputInfo(&ii, j) == 0; j++) {
        if (!ii.szName || !ii.pVal || ii.nType != BIT_DIGITAL) continue;
        for (int p = 0; p < 2; p++) {
            char pfx[4]; snprintf(pfx, sizeof(pfx), "P%d ", p + 1);
            if (strncmp(ii.szName, pfx, 3) != 0) continue;
            const char* n = ii.szName + 3;
            PlayerPtrs& pi = s_players[p];
            if      (!strcmp(n, "Up"))       pi.up      = ii.pVal;
            else if (!strcmp(n, "Down"))     pi.dn      = ii.pVal;
            else if (!strcmp(n, "Left"))     pi.lt      = ii.pVal;
            else if (!strcmp(n, "Right"))    pi.rt      = ii.pVal;
            // Generic arcade naming
            else if (!strcmp(n, "Button 1"))      pi.btn[0] = ii.pVal;
            else if (!strcmp(n, "Button 2"))      pi.btn[1] = ii.pVal;
            else if (!strcmp(n, "Button 3"))      pi.btn[2] = ii.pVal;
            else if (!strcmp(n, "Button 4"))      pi.btn[3] = ii.pVal;
            else if (!strcmp(n, "Button 5"))      pi.btn[4] = ii.pVal;
            else if (!strcmp(n, "Button 6"))      pi.btn[5] = ii.pVal;
            // NeoGeo uses A/B/C/D instead of numbered buttons.
            else if (!strcmp(n, "Button A"))      pi.btn[0] = ii.pVal;
            else if (!strcmp(n, "Button B"))      pi.btn[1] = ii.pVal;
            else if (!strcmp(n, "Button C"))      pi.btn[2] = ii.pVal;
            else if (!strcmp(n, "Button D"))      pi.btn[3] = ii.pVal;
            // CPS3/CPS fighter naming (also used by CPS1/CPS2)
            else if (!strcmp(n, "Weak Punch"))    pi.btn[0] = ii.pVal;
            else if (!strcmp(n, "Medium Punch"))  pi.btn[1] = ii.pVal;
            else if (!strcmp(n, "Strong Punch"))  pi.btn[2] = ii.pVal;
            else if (!strcmp(n, "Weak Kick"))     pi.btn[3] = ii.pVal;
            else if (!strcmp(n, "Medium Kick"))   pi.btn[4] = ii.pVal;
            else if (!strcmp(n, "Strong Kick"))   pi.btn[5] = ii.pVal;
            // Warzard/Red Earth use Attack instead of Punch/Kick
            else if (!strcmp(n, "Weak Attack"))   pi.btn[0] = ii.pVal;
            else if (!strcmp(n, "Medium Attack")) pi.btn[1] = ii.pVal;
            else if (!strcmp(n, "Strong Attack")) pi.btn[2] = ii.pVal;
            else if (!strcmp(n, "Start"))         pi.start  = ii.pVal;
        }
        // Coin is shared / per-player depending on game
        if (!strcmp(ii.szName, "Coin 1") || !strcmp(ii.szName, "P1 Coin"))
            s_players[0].coin = ii.pVal;
        if (!strcmp(ii.szName, "Coin 2") || !strcmp(ii.szName, "P2 Coin"))
            s_players[1].coin = ii.pVal;
        const char* info = ii.szInfo ? ii.szInfo : "";
        if (!strcmp(info, "diag") || !strcmp(ii.szName, "Diagnostic") || !strcmp(ii.szName, "Test") || !strcmp(ii.szName, "Test 1"))
            s_diag = ii.pVal;
        if (!strcmp(info, "service") || !strcmp(ii.szName, "Service"))
            s_service = ii.pVal;
        if (!strcmp(info, "reset") || !strcmp(ii.szName, "Reset"))
            s_reset = ii.pVal;
        if (ii.nType == BIT_DIPSWITCH && !strcmp(ii.szName, "Dip 1"))
            s_neogeo_setting_dip = ii.pVal;
    }
}

static inline void write_btn(UINT8* ptr, bool pressed) {
    if (ptr) *ptr = pressed ? 0xFF : 0x00;
}

static void apply_input(int p, uint32_t bits) {
    PlayerPtrs& pi = s_players[p];
    write_btn(pi.up,     bits & (1u << 0));
    write_btn(pi.dn,     bits & (1u << 1));
    write_btn(pi.lt,     bits & (1u << 2));
    write_btn(pi.rt,     bits & (1u << 3));
    for (int b = 0; b < 6; b++)
        write_btn(pi.btn[b], bits & (1u << (4 + b)));
    write_btn(pi.start,  bits & (1u << 10));
    write_btn(pi.coin,   bits & (1u << 11));
}

// ── Save-state helpers (for rollback netplay) ─────────────────────────────────
static int     s_state_len    = 0;
static UINT8*  s_state_rw_ptr = nullptr;

static INT32 acb_measure(struct BurnArea* ba) {
    s_state_len += ba->nLen; return 0;
}
static INT32 acb_write(struct BurnArea* ba) {
    memcpy(s_state_rw_ptr, ba->Data, ba->nLen);
    s_state_rw_ptr += ba->nLen; return 0;
}
static INT32 acb_read(struct BurnArea* ba) {
    memcpy(ba->Data, s_state_rw_ptr, ba->nLen);
    s_state_rw_ptr += ba->nLen; return 0;
}

// ── NVRAM / EEPROM serialization ─────────────────────────────────────────────
// CPS3 and some other drivers keep NVRAM in-memory, while CPS2 cabinet/operator
// settings live in the serial EEPROM device. Capture both so JS can save/load a
// single .nv blob that actually includes settings like SSF2T difficulty.
static INT32  s_nvram_len    = 0;
static UINT8* s_nvram_cursor = nullptr;

static INT32 nvram_measure(struct BurnArea* ba) { s_nvram_len += ba->nLen; return 0; }
static INT32 nvram_read   (struct BurnArea* ba) {
    memcpy(s_nvram_cursor, ba->Data, ba->nLen); s_nvram_cursor += ba->nLen; return 0;
}
static INT32 nvram_write  (struct BurnArea* ba) {
    memcpy(ba->Data, s_nvram_cursor, ba->nLen); s_nvram_cursor += ba->nLen; return 0;
}

// ── Stub callbacks ────────────────────────────────────────────────────────────
static INT32 progress_range(double) { return 0; }
static INT32 progress_update(double d, const TCHAR* t, bool) {
    if (t) printf("[fw] loading %.0f%%\n", d * 100.0); return 0;
}

// ── WASM-exported API ─────────────────────────────────────────────────────────
extern "C" {

// Initialize emulator with a ROM zip already written to the Emscripten FS.
// zip_path : path to file on FS, e.g. "/roms/sfiii3.zip"
// game_name: FBNeo internal name, e.g. "sfiii3"
// Returns 0 on success, negative on error.
// Register an optional secondary zip the loader searches for ROMs that
// aren't in the main game zip. Used for the NeoGeo BIOS (neogeo.zip).
// Pass an empty string or nullptr to clear.
EMSCRIPTEN_KEEPALIVE
void fw_set_bios_zip(const char* path) {
    if (path && path[0]) {
        strncpy(s_bios_zip_path, path, sizeof(s_bios_zip_path) - 1);
        s_bios_zip_path[sizeof(s_bios_zip_path) - 1] = '\0';
    } else {
        s_bios_zip_path[0] = '\0';
    }
}

EMSCRIPTEN_KEEPALIVE
int fw_init(const char* zip_path, const char* game_name) {
    strncpy(s_zip_path, zip_path, sizeof(s_zip_path) - 1);

    static bool s_lib_inited = false;
    if (!s_lib_inited) {
        if (BurnLibInit() != 0) {
            printf("[fw] BurnLibInit failed\n");
            return -3;
        }
        s_lib_inited = true;
        printf("[fw] BurnLibInit ok, %u drivers\n", nBurnDrvCount);
    }

    // Find driver by name
    bool found = false;
    for (UINT32 i = 0; i < nBurnDrvCount; i++) {
        nBurnDrvActive = i;
        if (!strcmp(BurnDrvGetTextA(DRV_NAME), game_name)) { found = true; break; }
    }
    if (!found) {
        printf("[fw] driver not found: %s (total drivers: %u)\n", game_name, nBurnDrvCount);
        return -1;
    }

    BurnExtLoadRom                 = ext_load_rom;
    BurnHighCol                    = highcol_rgb565;
    BurnExtProgressRangeCallback   = progress_range;
    BurnExtProgressUpdateCallback  = progress_update;
    BurnExtCartridgeSetupCallback  = nullptr;

    nBurnBpp       = 2;      // RGB565 internal; expanded to RGBA8 per frame.
    nBurnSoundRate = 44100;

    if (BurnDrvInit() != 0) {
        printf("[fw] BurnDrvInit failed\n");
        return -2;
    }

    INT32 w = 0, h = 0;
    BurnDrvGetFullSize(&w, &h);
    s_fb_w = w; s_fb_h = h;

    free(s_fb16);
    free(s_framebuf);
    s_fb16      = (uint16_t*)malloc((size_t)w * h * 2);
    s_framebuf  = (uint8_t*) malloc((size_t)w * h * 4);
    nBurnPitch  = w * 2;
    pBurnDraw   = (uint8_t*)s_fb16;

    // Audio buffer — sized for one frame of stereo samples
    free(s_audiobuf);
    s_audiobuf   = (int16_t*)malloc((size_t)nBurnSoundLen * 2 * sizeof(int16_t));
    pBurnSoundOut = s_audiobuf;

    map_inputs();

    printf("[fw] init ok: %s  %dx%d  audio=%d samples/frame\n",
           game_name, w, h, nBurnSoundLen);
    printf("[fw] cabinet inputs: diag=%p service=%p reset=%p\n",
           s_diag, s_service, s_reset);
    return 0;
}

EMSCRIPTEN_KEEPALIVE
void fw_exit() {
    BurnDrvExit();
    free(s_fb16);      s_fb16      = nullptr;
    free(s_framebuf);  s_framebuf  = nullptr;
    free(s_audiobuf);  s_audiobuf  = nullptr;
}

// Run one emulated frame. p1/p2 are bitmasks (see bit layout above).
EMSCRIPTEN_KEEPALIVE
void fw_run_frame(uint32_t p1, uint32_t p2) {
    apply_input(0, p1);
    apply_input(1, p2);
    // Cabinet-level buttons ride in P1's bits 12-14.
    write_btn(s_diag,    p1 & (1u << 12));
    write_btn(s_service, p1 & (1u << 13));
    write_btn(s_reset,   p1 & (1u << 14));
    if (s_neogeo_setting_dip) {
        if (p1 & (1u << 15)) *s_neogeo_setting_dip |= 0x01;
        else                 *s_neogeo_setting_dip &= 0xFE;
    }
    BurnDrvFrame();

    // RGB565 → RGBA8 for canvas ImageData.
    const int32_t n = s_fb_w * s_fb_h;
    const uint16_t* src = s_fb16;
    uint8_t* dst = s_framebuf;
    for (int32_t i = 0; i < n; i++) {
        uint16_t p = src[i];
        uint8_t r = (p >> 11) & 0x1F;
        uint8_t g = (p >>  5) & 0x3F;
        uint8_t b =  p        & 0x1F;
        dst[0] = (r << 3) | (r >> 2);
        dst[1] = (g << 2) | (g >> 4);
        dst[2] = (b << 3) | (b >> 2);
        dst[3] = 0xFF;
        dst += 4;
    }
}

EMSCRIPTEN_KEEPALIVE uint8_t* fw_get_framebuffer()     { return s_framebuf; }
EMSCRIPTEN_KEEPALIVE int      fw_get_width()            { return s_fb_w; }
EMSCRIPTEN_KEEPALIVE int      fw_get_height()           { return s_fb_h; }

// Returns the cabinet's intended rotation in degrees for vertical games:
//   0   → horizontal cabinet (default)
//   90  → tate / vertical cabinet, rotated 90° CW from framebuffer
// This is the angle JS should rotate the displayed image so the player
// sees the game in its intended orientation.
EMSCRIPTEN_KEEPALIVE int fw_get_orientation() {
    INT32 flags = BurnDrvGetFlags();
    if (!(flags & BDF_ORIENTATION_VERTICAL)) return 0;
    // BDF_ORIENTATION_FLIPPED inverts the rotation direction (so e.g.
    // Cave's "upright" cabinets vs "flipped" ones come out the right way up).
    return (flags & BDF_ORIENTATION_FLIPPED) ? 90 : 270;
}
EMSCRIPTEN_KEEPALIVE int16_t* fw_get_audio()            { return s_audiobuf; }
EMSCRIPTEN_KEEPALIVE int      fw_get_audio_samples()    { return nBurnSoundLen; }
EMSCRIPTEN_KEEPALIVE int      fw_get_audio_rate()       { return nBurnSoundRate; }
EMSCRIPTEN_KEEPALIVE int      fw_get_fps_x100()         { return nBurnFPS; }

// Returns the byte size of a full save state (use to allocate buffer on JS side).
EMSCRIPTEN_KEEPALIVE
int fw_state_size() {
    INT32 nMin = 0;
    s_state_len = 0;
    BurnAcb = acb_measure;
    BurnAreaScan(ACB_FULLSCAN | ACB_READ, &nMin);
    return s_state_len;
}

// Serialize current state into caller-provided buffer (must be >= fw_state_size()).
EMSCRIPTEN_KEEPALIVE
void fw_save_state(uint8_t* buf) {
    INT32 nMin = 0;
    s_state_rw_ptr = buf;
    BurnAcb = acb_write;
    BurnAreaScan(ACB_FULLSCAN | ACB_READ, &nMin);
}

// Restore state from buffer.
EMSCRIPTEN_KEEPALIVE
void fw_load_state(const uint8_t* buf) {
    INT32 nMin = 0;
    s_state_rw_ptr = const_cast<UINT8*>(buf);
    BurnAcb = acb_read;
    BurnAreaScan(ACB_FULLSCAN | ACB_WRITE, &nMin);
}

// ── NVRAM API ─────────────────────────────────────────────────────────────────
EMSCRIPTEN_KEEPALIVE
int fw_nvram_size() {
    INT32 nMin = 0;
    s_nvram_len = 0;
    BurnAcb = nvram_measure;
    BurnAreaScan(ACB_NVRAM | ACB_EEPROM | ACB_READ, &nMin);
    return s_nvram_len;
}

EMSCRIPTEN_KEEPALIVE
void fw_nvram_save(uint8_t* buf) {
    INT32 nMin = 0;
    s_nvram_cursor = buf;
    BurnAcb = nvram_read;
    BurnAreaScan(ACB_NVRAM | ACB_EEPROM | ACB_READ, &nMin);
}

EMSCRIPTEN_KEEPALIVE
void fw_nvram_load(const uint8_t* buf) {
    INT32 nMin = 0;
    s_nvram_cursor = const_cast<UINT8*>(buf);
    BurnAcb = nvram_write;
    BurnAreaScan(ACB_NVRAM | ACB_EEPROM | ACB_WRITE, &nMin);
}

// Driver enumeration (for debug / rom-name lookup in JS).
EMSCRIPTEN_KEEPALIVE uint32_t    fw_driver_count()           { return nBurnDrvCount; }
EMSCRIPTEN_KEEPALIVE const char* fw_driver_name(uint32_t i)  {
    nBurnDrvActive = i; return BurnDrvGetTextA(DRV_NAME);
}
EMSCRIPTEN_KEEPALIVE const char* fw_driver_fullname(uint32_t i) {
    nBurnDrvActive = i; return BurnDrvGetTextA(DRV_FULLNAME);
}

// Memory peek — read `len` bytes from the active main CPU's address space
// into `out`. Dispatches by hardware-family prefix:
//   CPS3                                   → SH-2 bus
//   CPS1 / CPS2 / NeoGeo / Cave / Toaplan / Psikyo → M68K bus
// Returns 1 on success, 0 if hardware family isn't supported (yet).
EMSCRIPTEN_KEEPALIVE int fw_peek(uint32_t addr, uint32_t len, uint8_t* out) {
    INT32 hw     = BurnDrvGetHardwareCode();
    INT32 prefix = hw & 0x7F000000;

    if (prefix == HARDWARE_PREFIX_CPS3) {
        Sh2Open(0);
        for (uint32_t i = 0; i < len; ++i) out[i] = Sh2ReadByte(addr + i);
        Sh2Close();
        return 1;
    }
    if (prefix == HARDWARE_PREFIX_CAPCOM
     || prefix == HARDWARE_PREFIX_SNK
     || prefix == HARDWARE_PREFIX_CAVE
     || prefix == HARDWARE_PREFIX_TOAPLAN
     || prefix == HARDWARE_PREFIX_PSIKYO
     || prefix == HARDWARE_PREFIX_CPS2) {
        SekOpen(0);
        for (uint32_t i = 0; i < len; ++i) out[i] = (uint8_t)SekReadByte(addr + i);
        SekClose();
        return 1;
    }
    return 0;
}

// Memory poke — write one byte into the active main CPU's address space.
// This is intentionally low-level and currently only used by console debug
// helpers for RAM hunting / local research assists. JS should keep this out of
// ranked, challenge, netplay, and achievement validation paths.
EMSCRIPTEN_KEEPALIVE int fw_poke(uint32_t addr, uint8_t value) {
    INT32 hw     = BurnDrvGetHardwareCode();
    INT32 prefix = hw & 0x7F000000;

    if (prefix == HARDWARE_PREFIX_CPS3) {
        Sh2Open(0);
        Sh2WriteByte(addr, value);
        Sh2Close();
        return 1;
    }
    if (prefix == HARDWARE_PREFIX_CAPCOM
     || prefix == HARDWARE_PREFIX_SNK
     || prefix == HARDWARE_PREFIX_CAVE
     || prefix == HARDWARE_PREFIX_TOAPLAN
     || prefix == HARDWARE_PREFIX_PSIKYO
     || prefix == HARDWARE_PREFIX_CPS2) {
        SekOpen(0);
        SekWriteByte(addr, value);
        SekClose();
        return 1;
    }
    return 0;
}

// Patch a byte in the active Neo Geo 68K cartridge ROM after the driver has
// loaded it. This is for fixed per-game emulation profiles, not
// user-facing cheat/debug RAM pokes. `expected` may be >255 to skip the guard.
EMSCRIPTEN_KEEPALIVE int fw_patch_neogeo_68k_rom(uint32_t offset, uint32_t expected, uint32_t value) {
    INT32 hw = BurnDrvGetHardwareCode();
    if ((hw & 0x7F000000) != HARDWARE_PREFIX_SNK || !Neo68KROMActive) return 0;
    if (offset >= nAllCodeSize) return -2;
    UINT8 oldValue = Neo68KROMActive[offset];
    if (expected <= 0xFF && oldValue != (UINT8)expected) {
        printf("[fw] NeoGeo ROM patch guard failed @%06X: expected=%02X actual=%02X\n",
               offset, (UINT8)expected, oldValue);
        return -1;
    }
    Neo68KROMActive[offset] = (UINT8)value;
    printf("[fw] NeoGeo ROM patched @%06X: %02X -> %02X\n", offset, oldValue, (UINT8)value);
    return 1;
}

} // extern "C"
