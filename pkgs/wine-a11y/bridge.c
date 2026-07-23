/* wine-a11y bridge.c: the speech backend layer + NVDA controller RPC server.
 *
 * Registers the same local RPC endpoint a real NVDA would
 * (ncalrpc:[NvdaCtlr.<session>.<desktop>]), so the unmodified
 * nvdaControllerClient.dll every game ships connects to us thinking NVDA is
 * running. Speech is forwarded to prism's winelib bridges (Orca via D-Bus
 * when it's up, speech-dispatcher otherwise), dlopen'd from the nix store
 * by their unix paths — no Wine DLL search involved.
 *
 * The same speech layer is called directly by the screen reader (reader.c)
 * via a11y_speak_utf8 — the reader no longer round-trips through RPC.
 *
 * Built as a winelib exe (winegcc): Win32 APIs on one side (rpcrt4),
 * host-side dlopen on the other. One 64-bit instance serves 32- and 64-bit
 * games alike, since RPC crosses the process boundary.
 */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>

#include "nvdaController.h"
#include "wine-a11y.h"

#ifndef BRIDGE_DIR
#error "BRIDGE_DIR must point at prism's winelib install directory"
#endif

/* Mirrors PRISM_WINELIB_ABI from prism's bridge headers: the bridges export
 * ms_abi entry points so PE code can call them; we must match. */
#if defined(__x86_64__)
#define BRIDGE_ABI __attribute__((ms_abi))
#else
#define BRIDGE_ABI
#endif

typedef int(BRIDGE_ABI *bridge_available_fn)(void);
typedef int(BRIDGE_ABI *bridge_create_fn)(void **out);
typedef void(BRIDGE_ABI *bridge_destroy_fn)(void *h);
typedef int(BRIDGE_ABI *bridge_speak_fn)(void *h, const char *text);
typedef int(BRIDGE_ABI *bridge_stop_fn)(void *h);

struct bridge {
    const char *soname;
    const char *prefix; /* symbol prefix, e.g. "prism_orca" */
    void *dl;
    bridge_available_fn available;
    bridge_create_fn create;
    bridge_destroy_fn destroy;
    bridge_speak_fn speak;
    bridge_stop_fn stop;
    void *instance;
};

static struct bridge bridges[] = {
    { "prism_orca_bridge.dll.so", "prism_orca" },
    { "prism_speech_dispatcher_bridge.dll.so", "prism_speechd" },
};
#define N_BRIDGES (sizeof(bridges) / sizeof(bridges[0]))

static struct bridge *active; /* guarded by lock */
static CRITICAL_SECTION lock;
static DWORD last_upgrade_tick; /* throttles the prefer-higher-priority probe */

/* How often to re-check whether a higher-priority backend (Orca) has come
 * up while we're on a fallback. An availability probe can hit D-Bus, so
 * this is throttled rather than run on every utterance. */
#define UPGRADE_PROBE_MS 3000

static void *bridge_sym(struct bridge *b, const char *suffix)
{
    char name[128];
    snprintf(name, sizeof(name), "%s_%s", b->prefix, suffix);
    return dlsym(b->dl, name);
}

static int bridge_load(struct bridge *b)
{
    char path[1024];

    if (b->dl)
        return 1;
    snprintf(path, sizeof(path), "%s/%s", BRIDGE_DIR, b->soname);
    b->dl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!b->dl) {
        fprintf(stderr, "wine-a11y: dlopen %s: %s\n", path, dlerror());
        return 0;
    }
    b->available = (bridge_available_fn)bridge_sym(b, "available");
    b->create = (bridge_create_fn)bridge_sym(b, "create");
    b->destroy = (bridge_destroy_fn)bridge_sym(b, "destroy");
    b->speak = (bridge_speak_fn)bridge_sym(b, "speak");
    b->stop = (bridge_stop_fn)bridge_sym(b, "stop");
    if (!b->available || !b->create || !b->destroy || !b->speak || !b->stop) {
        fprintf(stderr, "wine-a11y: %s: missing exports\n", path);
        dlclose(b->dl);
        b->dl = NULL;
        return 0;
    }
    return 1;
}

/* Pick the first (highest-priority) bridge that is currently available.
 * Called with lock held. Re-probed when we have no backend or a speak
 * fails; maybe_upgrade_backend() handles the reverse case (a better
 * backend appearing while a fallback is working). */
static struct bridge *pick_backend(void)
{
    for (size_t i = 0; i < N_BRIDGES; i++) {
        struct bridge *b = &bridges[i];
        if (!bridge_load(b))
            continue;
        if (!b->available())
            continue;
        if (!b->instance && !b->create(&b->instance)) {
            b->instance = NULL;
            continue;
        }
        return b;
    }
    return NULL;
}

static void drop_backend(void)
{
    if (active && active->instance) {
        active->destroy(active->instance);
        active->instance = NULL;
    }
    active = NULL;
}

/* If a backend ranked above the active one has become available — the
 * usual case being Orca starting after we fell back to speech-dispatcher —
 * switch to it, so speech returns to the user's real screen reader without
 * a bridge restart. Throttled by UPGRADE_PROBE_MS. Called with lock held. */
static void maybe_upgrade_backend(void)
{
    DWORD now;

    if (!active || active == &bridges[0])
        return; /* already on the top-priority backend */
    now = GetTickCount();
    if (now - last_upgrade_tick < UPGRADE_PROBE_MS)
        return;
    last_upgrade_tick = now;

    for (struct bridge *b = bridges; b < active; b++) {
        if (!bridge_load(b) || !b->available())
            continue;
        if (!b->instance && !b->create(&b->instance)) {
            b->instance = NULL;
            continue;
        }
        drop_backend();   /* tear down the lower-priority instance */
        active = b;
        return;
    }
}

static char *utf16_to_utf8(const wchar_t *ws)
{
    int len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    char *s;

    if (len <= 0)
        return NULL;
    s = malloc(len);
    if (!s)
        return NULL;
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, s, len, NULL, NULL);
    return s;
}

/* Drop <...> tags in place; games hand us SSML but the bridges take text.
 * (Entities are left alone: speech synths cope with the common ones.) */
static void strip_ssml(char *s)
{
    char *out = s;
    int in_tag = 0;

    for (; *s; s++) {
        if (*s == '<')
            in_tag = 1;
        else if (*s == '>' && in_tag)
            in_tag = 0;
        else if (!in_tag)
            *out++ = *s;
    }
    *out = '\0';
}

static error_status_t speak_utf8(char *text, int interrupt)
{
    error_status_t status = ERROR_SUCCESS;

    EnterCriticalSection(&lock);
    if (!active)
        active = pick_backend();
    else
        maybe_upgrade_backend();
    if (active && interrupt)
        active->stop(active->instance);
    if (!active || !active->speak(active->instance, text)) {
        /* Backend gone (Orca quit?) — re-probe once and retry. */
        drop_backend();
        active = pick_backend();
        if (!active || !active->speak(active->instance, text))
            status = ERROR_NOT_READY;
    }
    LeaveCriticalSection(&lock);
    return status;
}

/* ---- public speech layer (wine-a11y.h) ---- */

void a11y_speech_init(void)
{
    InitializeCriticalSection(&lock);
}

/* Direct entry for the screen reader (reader.c): no RPC round-trip. */
void a11y_speak_utf8(const char *utf8, int interrupt)
{
    char *dup;

    if (!utf8 || !*utf8)
        return;
    /* speak_utf8 takes a mutable buffer (SSML stripping happens upstream);
     * copy so a string literal / const caller is safe. */
    dup = strdup(utf8);
    if (!dup)
        return;
    speak_utf8(dup, interrupt);
    free(dup);
}

/* ---- NvdaController ---- */

error_status_t __stdcall testIfRunning(handle_t IDL_handle)
{
    (void)IDL_handle;
    return ERROR_SUCCESS;
}

error_status_t __stdcall speakText(handle_t IDL_handle, const wchar_t *text)
{
    char *s;
    error_status_t status;

    (void)IDL_handle;
    if (!text)
        return ERROR_INVALID_PARAMETER;
    s = utf16_to_utf8(text);
    if (!s)
        return ERROR_OUTOFMEMORY;
    status = speak_utf8(s, 0);
    free(s);
    return status;
}

error_status_t __stdcall cancelSpeech(handle_t IDL_handle)
{
    (void)IDL_handle;
    EnterCriticalSection(&lock);
    if (active)
        active->stop(active->instance);
    LeaveCriticalSection(&lock);
    return ERROR_SUCCESS;
}

error_status_t __stdcall brailleMessage(handle_t IDL_handle, const wchar_t *message)
{
    /* Games typically send the same text to speech and braille; speaking it
     * twice would stutter, and there's no braille path here. Accept + drop. */
    (void)IDL_handle;
    (void)message;
    return ERROR_SUCCESS;
}

/* ---- NvdaController2 ---- */

error_status_t __stdcall getProcessId(handle_t IDL_handle, ULONG *pid)
{
    (void)IDL_handle;
    if (!pid)
        return ERROR_INVALID_PARAMETER;
    *pid = GetCurrentProcessId();
    return ERROR_SUCCESS;
}

error_status_t __stdcall speakSsml(handle_t IDL_handle, const wchar_t *ssml,
                                   const SYMBOL_LEVEL symbolLevel,
                                   const SPEECH_PRIORITY priority,
                                   const boolean asynchronous)
{
    char *s;
    error_status_t status;

    (void)IDL_handle;
    (void)symbolLevel;
    (void)asynchronous; /* we always return promptly; no mark callbacks */
    if (!ssml)
        return ERROR_INVALID_PARAMETER;
    s = utf16_to_utf8(ssml);
    if (!s)
        return ERROR_OUTOFMEMORY;
    strip_ssml(s);
    status = speak_utf8(s, priority == SPEECH_PRIORITY_NOW);
    free(s);
    return status;
}

/* ---- NvdaController3 ---- */

error_status_t __stdcall isSpeaking(handle_t IDL_handle, boolean *speaking)
{
    /* The bridges expose no queue state; claiming silence keeps callers'
     * wait-loops from hanging. */
    (void)IDL_handle;
    if (!speaking)
        return ERROR_INVALID_PARAMETER;
    *speaking = 0;
    return ERROR_SUCCESS;
}

/* ---- RPC plumbing ---- */

void __RPC_FAR *__RPC_USER MIDL_user_allocate(SIZE_T len)
{
    return malloc(len);
}

void __RPC_USER MIDL_user_free(void __RPC_FAR *ptr)
{
    free(ptr);
}

/* Endpoint name must match what nvdaControllerClient composes:
 * "NvdaCtlr.<sessionId>.<desktopName>" (NVDA's generateDesktopSpecificNamespace).
 * Both sides run in the same prefix session/desktop, so computing it with
 * the same Win32 calls guarantees agreement. */
static int make_endpoint(WCHAR *buf, size_t len)
{
    DWORD session = 0;
    WCHAR desk[256] = L"Default";
    HDESK hdesk = GetThreadDesktop(GetCurrentThreadId());
    DWORD needed;

    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (hdesk)
        GetUserObjectInformationW(hdesk, UOI_NAME, desk, sizeof(desk), &needed);
    /* Output is bounded by construction: "NvdaCtlr." + a 10-digit session
     * + desk (GetUserObjectInformationW caps it at 255 WCHARs) stays well
     * inside the caller's 320-WCHAR buffer. */
    (void)len;
    return wsprintfW(buf, L"NvdaCtlr.%u.%s", (unsigned)session, desk) > 0;
}

/* RpcServerListen blocks, so it runs on its own thread; the reader owns the
 * main thread's message loop. RPC calls are serviced on runtime threads and
 * share the speech layer's lock with the reader. */
static DWORD WINAPI rpc_listen_thread(LPVOID arg)
{
    RPC_STATUS status;

    (void)arg;
    status = RpcServerListen(1, RPC_C_LISTEN_MAX_CALLS_DEFAULT, FALSE);
    fprintf(stderr, "wine-a11y: rpc listen ended: %ld\n", (long)status);
    return 0;
}

/* Set up the NVDA controller endpoint and start listening on a thread.
 * Returns 1 on success, 0 if the endpoint can't be claimed (the screen
 * reader still runs — apps just won't find an NVDA controller). */
int a11y_rpc_start(void)
{
    WCHAR endpoint[320];
    char *endpoint_utf8;
    RPC_STATUS status;

    if (!make_endpoint(endpoint, sizeof(endpoint) / sizeof(endpoint[0]))) {
        fprintf(stderr, "wine-a11y: cannot compose endpoint\n");
        return 0;
    }
    status = RpcServerUseProtseqEpW((RPC_WSTR)L"ncalrpc",
                                    RPC_C_PROTSEQ_MAX_REQS_DEFAULT,
                                    (RPC_WSTR)endpoint, NULL);
    if (status != RPC_S_OK) {
        fprintf(stderr, "wine-a11y: RpcServerUseProtseqEp: %ld\n", (long)status);
        return 0;
    }
    if (RpcServerRegisterIf(NvdaController_v1_0_s_ifspec, NULL, NULL) != RPC_S_OK ||
        RpcServerRegisterIf(NvdaController2_v1_0_s_ifspec, NULL, NULL) != RPC_S_OK ||
        RpcServerRegisterIf(NvdaController3_v1_0_s_ifspec, NULL, NULL) != RPC_S_OK) {
        fprintf(stderr, "wine-a11y: interface registration failed\n");
        return 0;
    }

    /* Host %ls expects 4-byte wchar_t; our WCHARs are 2-byte — log as UTF-8. */
    endpoint_utf8 = utf16_to_utf8(endpoint);
    fprintf(stderr, "wine-a11y: serving ncalrpc:[%s]\n",
            endpoint_utf8 ? endpoint_utf8 : "?");
    free(endpoint_utf8);

    if (!CreateThread(NULL, 0, rpc_listen_thread, NULL, 0, NULL)) {
        fprintf(stderr, "wine-a11y: cannot start rpc thread\n");
        return 0;
    }
    return 1;
}

/* Serving the controller endpoint isn't enough to look like NVDA. Screen-reader
 * abstraction libraries (Tolk, AccessibleOutput, ...) decide NVDA is present by
 * FIRST calling FindWindowW(L"wxWindowClassNR", L"NVDA") -- NVDA's own GUI is a
 * wxPython frame with exactly that class and title -- and only then talking to
 * nvdaControllerClient. With no such window they report "no screen reader", and
 * apps that assume one is always there crash: Reddit for Blind's WPF startup
 * does Tolk.DetectScreenReader().ToLower(), so a null detection throws a
 * NullReferenceException before the main window even opens.
 *
 * A hidden top-level window carrying NVDA's class and title makes that probe
 * succeed. It must be genuinely top-level (FindWindowW skips message-only
 * windows), but never shown, so it stays invisible. Nothing ever posts to it --
 * detectors only locate it and then speak over RPC -- so DefWindowProcW is a
 * sufficient window procedure. Created on the reader's thread so its message
 * loop owns and pumps it. */
int a11y_nvda_window_create(void)
{
    static const WCHAR cls[] = L"wxWindowClassNR";
    static const WCHAR title[] = L"NVDA";
    WNDCLASSW wc;
    HWND hwnd;

    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = cls;
    /* A duplicate-class error is harmless; only the window itself matters. */
    RegisterClassW(&wc);

    hwnd = CreateWindowExW(0, cls, title, WS_OVERLAPPEDWINDOW,
                           0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        fprintf(stderr, "wine-a11y: NVDA marker window failed: %lu\n",
                (unsigned long)GetLastError());
        return 0;
    }
    return 1;
}
