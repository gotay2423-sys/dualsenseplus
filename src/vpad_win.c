/*
 * DualSensePlus+ - Windows Virtual Controller backend (implements vpad.h).
 *
 * Dynamically loads ViGEmClient.dll at runtime using minimal C ABI typedefs
 * (zero external headers or .lib dependencies at compile time). When
 * ViGEmClient.dll + ViGEmBus are present, each player registers a virtual
 * X360 gamepad ("vigem_x360"). When absent, DualSensePlus+ falls back cleanly
 * to "workbench" mode so telemetry, stick tuning, circularity, calibration,
 * RGB lightbar, adaptive triggers, and rumble all work out of the box.
 */

#ifdef _WIN32

#include "vpad.h"
#include "dsplus_config.h"
#include "webui.h"

#include <windows.h>
#include <stdio.h>
#include <string.h>

/* ---- Minimal ViGEmClient C ABI (runtime LoadLibrary only) --------------- */

typedef void     *PVIGEM_CLIENT;
typedef void     *PVIGEM_TARGET;
typedef uint32_t  VIGEM_ERROR;

#define VIGEM_ERROR_NONE 0x20000000u

typedef struct {
    uint16_t wButtons;
    uint8_t  bLeftTrigger;
    uint8_t  bRightTrigger;
    int16_t  sThumbLX;
    int16_t  sThumbLY;
    int16_t  sThumbRX;
    int16_t  sThumbRY;
} dsplus_xusb_report_t;

typedef PVIGEM_CLIENT (*pfn_vigem_alloc)(void);
typedef VIGEM_ERROR   (*pfn_vigem_connect)(PVIGEM_CLIENT);
typedef PVIGEM_TARGET (*pfn_vigem_target_x360_alloc)(void);
typedef VIGEM_ERROR   (*pfn_vigem_target_add)(PVIGEM_CLIENT, PVIGEM_TARGET);
typedef VIGEM_ERROR   (*pfn_vigem_target_x360_update)(PVIGEM_CLIENT, PVIGEM_TARGET,
                                                      dsplus_xusb_report_t);
typedef VIGEM_ERROR   (*pfn_vigem_target_remove)(PVIGEM_CLIENT, PVIGEM_TARGET);
typedef void          (*pfn_vigem_target_free)(PVIGEM_TARGET);
typedef void          (*pfn_vigem_disconnect)(PVIGEM_CLIENT);
typedef void          (*pfn_vigem_free)(PVIGEM_CLIENT);

static HMODULE       g_vigem_dll;
static PVIGEM_CLIENT g_vigem_client;
static bool          g_vigem_tried;
static bool          g_vigem_ok;

static pfn_vigem_alloc              fn_alloc;
static pfn_vigem_connect            fn_connect;
static pfn_vigem_target_x360_alloc  fn_x360_alloc;
static pfn_vigem_target_add         fn_target_add;
static pfn_vigem_target_x360_update fn_x360_update;
static pfn_vigem_target_remove      fn_target_remove;
static pfn_vigem_target_free        fn_target_free;
static pfn_vigem_disconnect         fn_disconnect;
static pfn_vigem_free               fn_free;

/* Per-pad ViGEm target table indexed by vp->handle (0..DSPLUS_MAX_PADS-1). */
static PVIGEM_TARGET g_targets[DSPLUS_MAX_PADS];

static void vigem_try_init(void)
{
    if (g_vigem_tried)
        return;
    g_vigem_tried = true;

    /* Try beside DualSensePlus.exe first, then standard DLL search path. */
    char exe[260];
    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)(sizeof(exe) - 1));
    if (n > 0 && n < sizeof(exe)) {
        exe[n] = '\0';
        char *sep = strrchr(exe, '\\');
        if (sep) {
            *sep = '\0';
            char dll_path[300];
            snprintf(dll_path, sizeof(dll_path), "%s\\ViGEmClient.dll", exe);
            g_vigem_dll = LoadLibraryA(dll_path);
        }
    }
    if (!g_vigem_dll)
        g_vigem_dll = LoadLibraryA("ViGEmClient.dll");

    if (!g_vigem_dll) {
        DSPLUS_LOG("vpad_win: ViGEmClient.dll not found - running in Workbench mode "
                   "(telemetry, tuning, circularity, calibration, LEDs, rumble active)");
        dsplus_webui_set_vpad_mode("workbench");
        return;
    }

    fn_alloc         = (pfn_vigem_alloc)(void *)GetProcAddress(g_vigem_dll, "vigem_alloc");
    fn_connect       = (pfn_vigem_connect)(void *)GetProcAddress(g_vigem_dll, "vigem_connect");
    fn_x360_alloc    = (pfn_vigem_target_x360_alloc)(void *)GetProcAddress(g_vigem_dll, "vigem_target_x360_alloc");
    fn_target_add    = (pfn_vigem_target_add)(void *)GetProcAddress(g_vigem_dll, "vigem_target_add");
    fn_x360_update   = (pfn_vigem_target_x360_update)(void *)GetProcAddress(g_vigem_dll, "vigem_target_x360_update");
    fn_target_remove = (pfn_vigem_target_remove)(void *)GetProcAddress(g_vigem_dll, "vigem_target_remove");
    fn_target_free   = (pfn_vigem_target_free)(void *)GetProcAddress(g_vigem_dll, "vigem_target_free");
    fn_disconnect    = (pfn_vigem_disconnect)(void *)GetProcAddress(g_vigem_dll, "vigem_disconnect");
    fn_free          = (pfn_vigem_free)(void *)GetProcAddress(g_vigem_dll, "vigem_free");

    if (!fn_alloc || !fn_connect || !fn_x360_alloc || !fn_target_add ||
        !fn_x360_update || !fn_target_remove || !fn_target_free ||
        !fn_disconnect || !fn_free) {
        DSPLUS_LOG("vpad_win: ViGEmClient.dll missing exports - Workbench mode");
        FreeLibrary(g_vigem_dll);
        g_vigem_dll = NULL;
        dsplus_webui_set_vpad_mode("workbench");
        return;
    }

    g_vigem_client = fn_alloc();
    if (!g_vigem_client || fn_connect(g_vigem_client) != VIGEM_ERROR_NONE) {
        DSPLUS_LOG("vpad_win: ViGEmBus driver not connected - Workbench mode");
        if (g_vigem_client) {
            fn_free(g_vigem_client);
            g_vigem_client = NULL;
        }
        FreeLibrary(g_vigem_dll);
        g_vigem_dll = NULL;
        dsplus_webui_set_vpad_mode("workbench");
        return;
    }

    g_vigem_ok = true;
    DSPLUS_LOG("vpad_win: ViGEmBus connected (virtual X360 output active)");
    dsplus_webui_set_vpad_mode("vigem_x360");
}

static int16_t axis_x(uint8_t v)
{
    int s = ((int)v - 128) * 257;
    if (s < -32768) s = -32768;
    if (s > 32767)  s = 32767;
    return (int16_t)s;
}

static int16_t axis_y(uint8_t v)
{
    /* PlayStation Y increases downward; XInput Y increases upward. */
    int s = (128 - (int)v) * 257;
    if (s < -32768) s = -32768;
    if (s > 32767)  s = 32767;
    return (int16_t)s;
}

void dsplus_vpad_init(dsplus_vpad_t *vp)
{
    if (!vp)
        return;
    memset(vp, 0, sizeof(*vp));
    vp->fd = -1;
    vp->handle = -1;
}

int dsplus_vpad_open(dsplus_vpad_t *vp)
{
    if (!vp)
        return -1;
    vigem_try_init();
    vp->fd = 1;
    return 0;
}

uint32_t dsplus_vpad_resolve_user(int pad_index, uint32_t exclude_user,
                                  const char **source_out)
{
    (void)exclude_user;
    if (source_out)
        *source_out = g_vigem_ok ? "vigem_x360" : "workbench";
    return (pad_index == 0) ? DSPLUS_VPAD_USER_P1 : DSPLUS_VPAD_USER_P2;
}

int dsplus_vpad_create(dsplus_vpad_t *vp, uint32_t user_id)
{
    if (!vp)
        return -1;

    vp->bound_user = user_id;
    vp->add_calls++;

    int slot = (user_id == DSPLUS_VPAD_USER_P2) ? 1 : 0;
    if (slot < 0 || slot >= DSPLUS_MAX_PADS)
        slot = 0;

    if (!g_vigem_ok) {
        vp->handle = slot;
        vp->active = true;
        return 0;
    }

    if (g_targets[slot]) {
        fn_target_remove(g_vigem_client, g_targets[slot]);
        fn_target_free(g_targets[slot]);
        g_targets[slot] = NULL;
    }

    PVIGEM_TARGET tgt = fn_x360_alloc();
    if (!tgt)
        return -1;

    if (fn_target_add(g_vigem_client, tgt) != VIGEM_ERROR_NONE) {
        fn_target_free(tgt);
        return -1;
    }

    g_targets[slot] = tgt;
    vp->handle = slot;
    vp->active = true;
    return 0;
}

bool dsplus_vpad_is_active(const dsplus_vpad_t *vp)
{
    return vp && vp->active;
}

int dsplus_vpad_submit(dsplus_vpad_t *vp, const dsplus_pad_frame_t *frame)
{
    if (!vp || !vp->active || !frame)
        return -1;

    if (!g_vigem_ok)
        return 0;

    int slot = vp->handle;
    if (slot < 0 || slot >= DSPLUS_MAX_PADS || !g_targets[slot])
        return -1;

    dsplus_xusb_report_t rep;
    memset(&rep, 0, sizeof(rep));

    uint32_t b = frame->buttons;
    uint16_t wb = 0;

    if (b & DSPLUS_PAD_UP)       wb |= 0x0001u;
    if (b & DSPLUS_PAD_DOWN)     wb |= 0x0002u;
    if (b & DSPLUS_PAD_LEFT)     wb |= 0x0004u;
    if (b & DSPLUS_PAD_RIGHT)    wb |= 0x0008u;
    if (b & DSPLUS_PAD_OPTIONS)  wb |= 0x0010u; /* Start */
    if (b & DSPLUS_PAD_CREATE)   wb |= 0x0020u; /* Back  */
    if (b & DSPLUS_PAD_L3)       wb |= 0x0040u;
    if (b & DSPLUS_PAD_R3)       wb |= 0x0080u;
    if (b & DSPLUS_PAD_L1)       wb |= 0x0100u;
    if (b & DSPLUS_PAD_R1)       wb |= 0x0200u;
    if (b & DSPLUS_PAD_PS)       wb |= 0x0400u; /* Guide */
    if (b & DSPLUS_PAD_CROSS)    wb |= 0x1000u; /* A     */
    if (b & DSPLUS_PAD_CIRCLE)   wb |= 0x2000u; /* B     */
    if (b & DSPLUS_PAD_SQUARE)   wb |= 0x4000u; /* X     */
    if (b & DSPLUS_PAD_TRIANGLE) wb |= 0x8000u; /* Y     */

    rep.wButtons      = wb;
    rep.bLeftTrigger  = frame->l2_analog;
    rep.bRightTrigger = frame->r2_analog;
    rep.sThumbLX      = axis_x(frame->left_stick_x);
    rep.sThumbLY      = axis_y(frame->left_stick_y);
    rep.sThumbRX      = axis_x(frame->right_stick_x);
    rep.sThumbRY      = axis_y(frame->right_stick_y);

    return (fn_x360_update(g_vigem_client, g_targets[slot], rep) ==
            VIGEM_ERROR_NONE) ? 0 : -1;
}

void dsplus_vpad_destroy(dsplus_vpad_t *vp)
{
    if (!vp)
        return;

    int slot = vp->handle;
    if (g_vigem_ok && slot >= 0 && slot < DSPLUS_MAX_PADS && g_targets[slot]) {
        fn_target_remove(g_vigem_client, g_targets[slot]);
        fn_target_free(g_targets[slot]);
        g_targets[slot] = NULL;
    }

    vp->active = false;
    vp->handle = -1;
}

void dsplus_vpad_close(dsplus_vpad_t *vp)
{
    if (!vp)
        return;
    dsplus_vpad_destroy(vp);
    vp->fd = -1;

    /* If no targets remain, release the shared ViGEm client cleanly. */
    if (g_vigem_ok) {
        bool any = false;
        for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
            if (g_targets[i])
                any = true;
        }
        if (!any) {
            fn_disconnect(g_vigem_client);
            fn_free(g_vigem_client);
            g_vigem_client = NULL;
            FreeLibrary(g_vigem_dll);
            g_vigem_dll = NULL;
            g_vigem_ok = false;
            g_vigem_tried = false;
        }
    }
}

#endif /* _WIN32 */
