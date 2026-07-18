/* Exercises wine-a11y's NVDA endpoint exactly the way a game's
 * nvdaControllerClient.dll would: compose the desktop-specific ncalrpc
 * binding, then drive all three interfaces. Run inside the same prefix as
 * the server:
 *   wine wine-a11y-test.exe.so "text to speak"
 */

#include <windows.h>
#include <stdio.h>

#include "nvdaController.h"

void __RPC_FAR *__RPC_USER MIDL_user_allocate(SIZE_T len)
{
    return malloc(len);
}

void __RPC_USER MIDL_user_free(void __RPC_FAR *ptr)
{
    free(ptr);
}

int wmain(int argc, WCHAR **argv)
{
    WCHAR endpoint[320], desk[256] = L"Default";
    RPC_WSTR binding_str = NULL;
    handle_t handle = NULL;
    DWORD session = 0, needed;
    HDESK hdesk = GetThreadDesktop(GetCurrentThreadId());
    const WCHAR *text = argc > 1 ? argv[1] : L"NVDA bridge test successful";
    error_status_t err;
    ULONG pid = 0;
    boolean speaking = 2;

    ProcessIdToSessionId(GetCurrentProcessId(), &session);
    if (hdesk)
        GetUserObjectInformationW(hdesk, UOI_NAME, desk, sizeof(desk), &needed);
    wsprintfW(endpoint, L"NvdaCtlr.%u.%s", (unsigned)session, desk);
    {
        char ep8[640]; /* host %ls mismatches 2-byte WCHAR; print UTF-8 */
        WideCharToMultiByte(CP_UTF8, 0, endpoint, -1, ep8, sizeof(ep8), NULL, NULL);
        printf("binding to ncalrpc:[%s]\n", ep8);
    }

    if (RpcStringBindingComposeW(NULL, (RPC_WSTR)L"ncalrpc", NULL,
                                 (RPC_WSTR)endpoint, NULL, &binding_str) != RPC_S_OK ||
        RpcBindingFromStringBindingW(binding_str, &handle) != RPC_S_OK) {
        fprintf(stderr, "FAIL: cannot compose binding\n");
        return 1;
    }

    /* Probe first: the stubs raise SEH on transport errors (winelib's
     * RpcTryExcept is a no-op without compiler SEH), and an unhandled
     * exception means a winedbg session instead of a diagnostic. */
    if (RpcMgmtIsServerListening(handle) != RPC_S_OK) {
        printf("FAIL: no server listening on the endpoint (bridge not running?)\n");
        return 1;
    }

    RpcTryExcept {
        err = testIfRunning(handle);
        printf("testIfRunning: %lu %s\n", (unsigned long)err, err ? "FAIL" : "ok");

        err = speakText(handle, text);
        printf("speakText: %lu %s\n", (unsigned long)err, err ? "FAIL" : "ok");

        err = getProcessId(handle, &pid);
        printf("getProcessId: %lu pid=%lu %s\n", (unsigned long)err,
               (unsigned long)pid, err ? "FAIL" : "ok");

        err = speakSsml(handle, L"<speak>ssml <mark name=\"m1\"/>path works</speak>",
                        SYMBOL_LEVEL_UNCHANGED, SPEECH_PRIORITY_NORMAL, TRUE);
        printf("speakSsml: %lu %s\n", (unsigned long)err, err ? "FAIL" : "ok");

        err = isSpeaking(handle, &speaking);
        printf("isSpeaking: %lu val=%d %s\n", (unsigned long)err, (int)speaking,
               err ? "FAIL" : "ok");
    }
    RpcExcept(1) {
        printf("RPC FAIL: exception %lu (server not reachable?)\n",
               (unsigned long)RpcExceptionCode());
        return 1;
    }
    RpcEndExcept;

    RpcStringFreeW(&binding_str);
    RpcBindingFree(&handle);
    return 0;
}
