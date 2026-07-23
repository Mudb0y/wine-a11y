/* wine-a11y: the Wine accessibility stack — one in-prefix process that both
 * serves the NVDA controller endpoint (so apps that voice themselves, games
 * and OSARA, speak) and screen-reads generic Windows GUIs. Both paths share
 * one speech layer (prism -> Orca/speech-dispatcher).
 *
 * Split across three files:
 *   bridge.c  - speech backend layer + NVDA-controller RPC server
 *   reader.c  - the focus/typing screen reader (WinEvent + keyboard hooks)
 *   main.c    - singleton, wiring: start RPC, then run the reader
 */
#ifndef WINE_A11Y_H
#define WINE_A11Y_H

#include <windows.h>

/* Speech backend (bridge.c). a11y_speech_init() must run before any speak. */
void a11y_speech_init(void);
/* Speak UTF-8 text; interrupt != 0 cancels the current utterance first.
 * Thread-safe: called from both RPC worker threads and the reader thread. */
void a11y_speak_utf8(const char *utf8, int interrupt);

/* NVDA-controller RPC endpoint (bridge.c). Sets up the ncalrpc endpoint and
 * listens on a dedicated thread; returns 1 on success, 0 if the endpoint
 * could not be claimed (screen reader still runs). */
int a11y_rpc_start(void);

/* Create the hidden top-level window that makes NVDA-detecting libraries
 * (Tolk et al., which FindWindowW(L"wxWindowClassNR", L"NVDA") before trusting
 * the controller endpoint) conclude NVDA is running. Returns 1 on success, 0
 * if the window could not be created. Call it from the thread that pumps
 * messages (the reader). */
int a11y_nvda_window_create(void);

/* Screen reader (reader.c). Installs the hooks and runs the message loop on
 * the calling thread; blocks until the process exits. */
int a11y_reader_run(void);

#endif
