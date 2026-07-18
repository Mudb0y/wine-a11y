/* wine-a11y main: one instance per prefix. Bring up the speech layer, start
 * the NVDA controller endpoint on its own thread, then run the screen reader
 * on this thread (it owns the message loop the hooks need).
 *
 * Autostarted as a Wine service (see the wine.inf patch): services.exe
 * starts it on every prefix boot. The shell-script launcher means the SCM
 * control handshake can't complete, so we don't attempt it — services.exe
 * tolerates the non-reporting process and leaves it running, identical to a
 * manual/foreground launch. */

#include <windows.h>
#include <stdio.h>

#include "wine-a11y.h"

int main(void)
{
    CreateMutexA(NULL, TRUE, "Local\\wine-a11y-singleton");
    if (GetLastError() == ERROR_ALREADY_EXISTS)
        return 0;

    a11y_speech_init();
    if (!a11y_rpc_start())
        fprintf(stderr, "wine-a11y: NVDA endpoint unavailable; reader only\n");

    return a11y_reader_run();
}
