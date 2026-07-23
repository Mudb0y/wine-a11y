/* wine-a11y reader.c: focus/typing screen reader for Wine prefixes.
 *
 * Out-of-context WinEvent hooks watch every process in the prefix for focus
 * and foreground changes; the focused control is identified by its Win32
 * class and interrogated with the control's own message protocol (Wine's
 * oleacc has no IAccessible proxies for standard controls, so MSAA would
 * come back empty — class introspection is the reliable path). Apps that
 * do publish their own IAccessible can be upgraded to MSAA later.
 *
 * Speech goes straight to the shared speech layer (a11y_speak_utf8 in
 * bridge.c -> prism -> Orca/speech-dispatcher) — same process, no RPC.
 */

#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>

#include "wine-a11y.h"

static DWORD own_pid;

/* ---- speech ---- */

/* Interrupts the current utterance (the reader's announcements supersede
 * one another), then speaks. Shares the backend lock with the RPC path. */
static void speak(const WCHAR *text)
{
    char utf8[1024];

    if (!text || !*text)
        return;
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8),
                            NULL, NULL) <= 0)
        return;
    fprintf(stderr, "wine-a11y: %s\n", utf8);
    a11y_speak_utf8(utf8, 1);
}

/* ---- utterance assembly ---- */

static void append(WCHAR *buf, size_t cap, const WCHAR *part)
{
    size_t len = lstrlenW(buf);

    if (!part || !*part || len + lstrlenW(part) + 3 >= cap)
        return;
    if (len) {
        buf[len++] = L',';
        buf[len++] = L' ';
        buf[len] = 0;
    }
    lstrcpyW(buf + len, part);
}

/* Space join for roles and states, so "OK" + "button" reads as one phrase
 * ("OK button"), while values/items keep the comma pause of append(). */
static void appendw(WCHAR *buf, size_t cap, const WCHAR *part)
{
    size_t len = lstrlenW(buf);

    if (!part || !*part || len + lstrlenW(part) + 2 >= cap)
        return;
    if (len) {
        buf[len++] = L' ';
        buf[len] = 0;
    }
    lstrcpyW(buf + len, part);
}

/* Strip '&' accelerator markers and a trailing ':' label colon in place. */
static void tidy(WCHAR *s)
{
    WCHAR *out = s;

    for (; *s; s++)
        if (*s != L'&')
            *out++ = *s;
    *out = 0;
}

static void tidy_label(WCHAR *s)
{
    size_t len;

    tidy(s);
    len = lstrlenW(s);
    if (len && s[len - 1] == L':')
        s[len - 1] = 0;
}

static int get_text(HWND hwnd, WCHAR *buf, int cap)
{
    DWORD_PTR ok = 0;

    buf[0] = 0;
    if (!SendMessageTimeoutW(hwnd, WM_GETTEXT, cap, (LPARAM)buf,
                             SMTO_ABORTIFHUNG, 200, &ok))
        buf[0] = 0;
    return buf[0] != 0;
}

/* For unlabeled value controls (edits, combos, sliders), the dialog
 * convention is a Static sibling just before in Z-order. */
static void find_label(HWND hwnd, WCHAR *buf, int cap)
{
    HWND prev = hwnd;
    WCHAR cls[64];
    int hops;

    buf[0] = 0;
    for (hops = 0; hops < 3; hops++) {
        prev = GetWindow(prev, GW_HWNDPREV);
        if (!prev)
            return;
        if (!GetClassNameW(prev, cls, 64))
            return;
        if (!lstrcmpW(cls, L"Static") || !lstrcmpW(cls, L"Button")) {
            if (get_text(prev, buf, cap))
                tidy_label(buf);
            return;
        }
    }
}

static void describe_button(HWND hwnd, WCHAR *utt, size_t cap)
{
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    DWORD_PTR checked = 0;

    switch (style & BS_TYPEMASK) {
    case BS_CHECKBOX:
    case BS_AUTOCHECKBOX:
    case BS_3STATE:
    case BS_AUTO3STATE:
        SendMessageTimeoutW(hwnd, BM_GETCHECK, 0, 0, SMTO_ABORTIFHUNG, 200, &checked);
        appendw(utt, cap, L"check box");
        appendw(utt, cap, checked == BST_CHECKED ? L"checked" :
                          checked == BST_INDETERMINATE ? L"half checked" : L"not checked");
        break;
    case BS_RADIOBUTTON:
    case BS_AUTORADIOBUTTON:
        SendMessageTimeoutW(hwnd, BM_GETCHECK, 0, 0, SMTO_ABORTIFHUNG, 200, &checked);
        appendw(utt, cap, L"radio button");
        appendw(utt, cap, checked == BST_CHECKED ? L"checked" : L"not checked");
        break;
    case BS_GROUPBOX:
        appendw(utt, cap, L"grouping");
        break;
    default:
        appendw(utt, cap, L"button");
    }
}

static void describe_edit(HWND hwnd, WCHAR *utt, size_t cap, const WCHAR *text)
{
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);

    appendw(utt, cap, style & ES_READONLY ? L"read only edit" : L"edit");
    if (style & ES_PASSWORD)
        appendw(utt, cap, L"password");
    else
        append(utt, cap, text);
}

static void describe_listbox(HWND hwnd, WCHAR *utt, size_t cap)
{
    DWORD_PTR sel = (DWORD_PTR)-1, len = 0;
    WCHAR item[256];

    appendw(utt, cap, L"list");
    SendMessageTimeoutW(hwnd, LB_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 200, &sel);
    if ((LONG_PTR)sel < 0)
        return;
    SendMessageTimeoutW(hwnd, LB_GETTEXTLEN, sel, 0, SMTO_ABORTIFHUNG, 200, &len);
    if ((LONG_PTR)len < 0 || len >= 255)
        return;
    /* LB_GETTEXT is on user32's cross-process marshal list, like WM_GETTEXT */
    if (SendMessageTimeoutW(hwnd, LB_GETTEXT, sel, (LPARAM)item,
                            SMTO_ABORTIFHUNG, 200, &len) && item[0]) {
        tidy(item);
        append(utt, cap, item);
    }
}

/* ---- list view / tree view items ----
 *
 * LVM_GETITEMTEXT and TVM_GETITEM take struct pointers user32 won't
 * marshal, so the struct and text buffer must live in the target process:
 * VirtualAllocEx + Read/WriteProcessMemory around the SendMessage. The
 * struct layout depends on the *target's* bitness, not ours — a wow64
 * prefix runs 32-bit apps whose LVITEM/TVITEM pack pointers in 4 bytes. */

#define REMOTE_TEXT_MAX 512

struct remote_mem {
    HANDLE proc;
    BYTE *base;      /* remote allocation: struct area + text buffer */
    BYTE *text;      /* remote address of the text buffer */
    int is32;
};

static int remote_open(HWND hwnd, struct remote_mem *rm)
{
    DWORD pid = 0;
    BOOL wow = FALSE;

    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid)
        return 0;
    rm->proc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ |
                           PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION,
                           FALSE, pid);
    if (!rm->proc)
        return 0;
    IsWow64Process(rm->proc, &wow);
    rm->is32 = wow;
    rm->base = VirtualAllocEx(rm->proc, NULL,
                              256 + REMOTE_TEXT_MAX * sizeof(WCHAR),
                              MEM_COMMIT, PAGE_READWRITE);
    if (!rm->base) {
        CloseHandle(rm->proc);
        return 0;
    }
    rm->text = rm->base + 256;
    return 1;
}

static void remote_close(struct remote_mem *rm)
{
    VirtualFreeEx(rm->proc, rm->base, 0, MEM_RELEASE);
    CloseHandle(rm->proc);
}

/* Field-for-field images of LVITEMW/TVITEMW for each target bitness,
 * covering only the classic fields these messages read. */
struct lvitem64 {
    UINT mask; int iItem, iSubItem; UINT state, stateMask;
    ULONGLONG pszText; int cchTextMax, iImage; LONGLONG lParam; int iIndent;
};
struct lvitem32 {
    UINT mask; int iItem, iSubItem; UINT state, stateMask;
    DWORD pszText; int cchTextMax, iImage; LONG lParam; int iIndent;
};
struct tvitem64 {
    UINT mask; ULONGLONG hItem; UINT state, stateMask;
    ULONGLONG pszText; int cchTextMax, iImage, iSelectedImage, cChildren;
    LONGLONG lParam;
};
struct tvitem32 {
    UINT mask; DWORD hItem; UINT state, stateMask;
    DWORD pszText; int cchTextMax, iImage, iSelectedImage, cChildren;
    LONG lParam;
};

static int lv_item_text(HWND hwnd, int item, WCHAR *buf, int cap)
{
    struct remote_mem rm;
    struct lvitem64 lv64 = {0};
    struct lvitem32 lv32 = {0};
    DWORD_PTR copied = 0;
    SIZE_T got = 0;

    buf[0] = 0;
    if (!remote_open(hwnd, &rm))
        return 0;
    if (rm.is32) {
        lv32.pszText = (DWORD)(DWORD_PTR)rm.text;
        lv32.cchTextMax = REMOTE_TEXT_MAX;
        WriteProcessMemory(rm.proc, rm.base, &lv32, sizeof(lv32), NULL);
    } else {
        lv64.pszText = (ULONGLONG)(DWORD_PTR)rm.text;
        lv64.cchTextMax = REMOTE_TEXT_MAX;
        WriteProcessMemory(rm.proc, rm.base, &lv64, sizeof(lv64), NULL);
    }
    SendMessageTimeoutW(hwnd, LVM_GETITEMTEXTW, item, (LPARAM)rm.base,
                        SMTO_ABORTIFHUNG, 300, &copied);
    if (copied > 0 && copied < (DWORD_PTR)cap)
        ReadProcessMemory(rm.proc, rm.text, buf,
                          (copied + 1) * sizeof(WCHAR), &got);
    buf[cap - 1] = 0;
    remote_close(&rm);
    return buf[0] != 0;
}

/* Selected tree item: text, expanded/collapsed, and 1-based depth. */
static int tv_caret_text(HWND hwnd, WCHAR *buf, int cap,
                         int *expanded, int *children, int *level)
{
    struct remote_mem rm;
    struct tvitem64 tv64 = {0};
    struct tvitem32 tv32 = {0};
    DWORD_PTR caret = 0, ok = 0, parent;
    UINT state = 0;
    SIZE_T got = 0;

    buf[0] = 0;
    *expanded = *children = 0;
    *level = 1;
    SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_CARET, 0,
                        SMTO_ABORTIFHUNG, 200, &caret);
    if (!caret)
        return 0;
    if (!remote_open(hwnd, &rm))
        return 0;
    if (rm.is32) {
        tv32.mask = TVIF_TEXT | TVIF_STATE | TVIF_CHILDREN;
        tv32.hItem = (DWORD)caret;
        tv32.stateMask = TVIS_EXPANDED;
        tv32.pszText = (DWORD)(DWORD_PTR)rm.text;
        tv32.cchTextMax = REMOTE_TEXT_MAX;
        WriteProcessMemory(rm.proc, rm.base, &tv32, sizeof(tv32), NULL);
    } else {
        tv64.mask = TVIF_TEXT | TVIF_STATE | TVIF_CHILDREN;
        tv64.hItem = (ULONGLONG)caret;
        tv64.stateMask = TVIS_EXPANDED;
        tv64.pszText = (ULONGLONG)(DWORD_PTR)rm.text;
        tv64.cchTextMax = REMOTE_TEXT_MAX;
        WriteProcessMemory(rm.proc, rm.base, &tv64, sizeof(tv64), NULL);
    }
    SendMessageTimeoutW(hwnd, TVM_GETITEMW, 0, (LPARAM)rm.base,
                        SMTO_ABORTIFHUNG, 300, &ok);
    if (ok) {
        ReadProcessMemory(rm.proc, rm.text, buf,
                          (cap - 1) * sizeof(WCHAR), &got);
        buf[cap - 1] = 0;
        if (rm.is32) {
            ReadProcessMemory(rm.proc, rm.base, &tv32, sizeof(tv32), &got);
            state = tv32.state;
            *children = tv32.cChildren;
        } else {
            ReadProcessMemory(rm.proc, rm.base, &tv64, sizeof(tv64), &got);
            state = tv64.state;
            *children = tv64.cChildren;
        }
        *expanded = (state & TVIS_EXPANDED) != 0;
    }
    remote_close(&rm);

    for (parent = caret; *level < 32; (*level)++) {
        SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_PARENT, parent,
                            SMTO_ABORTIFHUNG, 200, &parent);
        if (!parent)
            break;
    }
    return buf[0] != 0;
}

static void describe_listview(HWND hwnd, WCHAR *utt, size_t cap)
{
    DWORD_PTR focused = (DWORD_PTR)-1, count = 0;
    WCHAR item[REMOTE_TEXT_MAX], pos[64];

    appendw(utt, cap, L"list view");
    SendMessageTimeoutW(hwnd, LVM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 200, &count);
    SendMessageTimeoutW(hwnd, LVM_GETNEXTITEM, (WPARAM)-1,
                        MAKELPARAM(LVNI_FOCUSED, 0), SMTO_ABORTIFHUNG, 200, &focused);
    if ((LONG_PTR)focused < 0) {
        wsprintfW(pos, L"%ld items", (LONG)count);
        append(utt, cap, pos);
        return;
    }
    if (lv_item_text(hwnd, (int)focused, item, REMOTE_TEXT_MAX)) {
        tidy(item);
        append(utt, cap, item);
    }
    wsprintfW(pos, L"%ld of %ld", (LONG)focused + 1, (LONG)count);
    append(utt, cap, pos);
}

static void describe_treeview(HWND hwnd, WCHAR *utt, size_t cap)
{
    WCHAR item[REMOTE_TEXT_MAX], lvl[32];
    int expanded, children, level;

    appendw(utt, cap, L"tree view");
    if (!tv_caret_text(hwnd, item, REMOTE_TEXT_MAX, &expanded, &children, &level))
        return;
    tidy(item);
    append(utt, cap, item);
    if (children)
        appendw(utt, cap, expanded ? L"expanded" : L"collapsed");
    wsprintfW(lvl, L"level %d", level);
    append(utt, cap, lvl);
}

static void describe_slider(HWND hwnd, WCHAR *utt, size_t cap)
{
    DWORD_PTR pos = 0, lo = 0, hi = 0;
    WCHAR val[64];

    appendw(utt, cap, L"slider");
    SendMessageTimeoutW(hwnd, TBM_GETPOS, 0, 0, SMTO_ABORTIFHUNG, 200, &pos);
    SendMessageTimeoutW(hwnd, TBM_GETRANGEMIN, 0, 0, SMTO_ABORTIFHUNG, 200, &lo);
    SendMessageTimeoutW(hwnd, TBM_GETRANGEMAX, 0, 0, SMTO_ABORTIFHUNG, 200, &hi);
    wsprintfW(val, L"%ld of %ld to %ld", (LONG)pos, (LONG)lo, (LONG)hi);
    append(utt, cap, val);
}

static void describe_tabs(HWND hwnd, WCHAR *utt, size_t cap)
{
    DWORD_PTR cur = 0, count = 0;
    WCHAR val[64];

    appendw(utt, cap, L"tab control");
    SendMessageTimeoutW(hwnd, TCM_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 200, &cur);
    SendMessageTimeoutW(hwnd, TCM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 200, &count);
    /* Tab label text needs memory in the target process (TCM_GETITEM takes
     * a struct pointer user32 won't marshal) — position only for now. */
    wsprintfW(val, L"tab %ld of %ld", (LONG)cur + 1, (LONG)count);
    append(utt, cap, val);
}

static void describe_control(HWND hwnd, WCHAR *utt, size_t cap)
{
    WCHAR cls[64], text[512], label[256];

    if (!GetClassNameW(hwnd, cls, 64))
        return;
    get_text(hwnd, text, 512);
    tidy(text);

    if (!lstrcmpW(cls, L"Button")) {
        append(utt, cap, text);
        describe_button(hwnd, utt, cap);
    } else if (!lstrcmpW(cls, L"Edit") || !lstrcmpW(cls, L"RICHEDIT50W") ||
               !lstrcmpW(cls, L"RichEdit20W") || !lstrcmpW(cls, L"RichEdit20A")) {
        find_label(hwnd, label, 256);
        append(utt, cap, label);
        describe_edit(hwnd, utt, cap, text);
    } else if (!lstrcmpW(cls, L"ComboBox") || !lstrcmpW(cls, L"ComboBoxEx32")) {
        find_label(hwnd, label, 256);
        append(utt, cap, label);
        appendw(utt, cap, L"combo box");
        append(utt, cap, text);
    } else if (!lstrcmpW(cls, L"ListBox") || !lstrcmpW(cls, L"ComboLBox")) {
        find_label(hwnd, label, 256);
        append(utt, cap, label);
        describe_listbox(hwnd, utt, cap);
    } else if (!lstrcmpW(cls, L"msctls_trackbar32")) {
        find_label(hwnd, label, 256);
        append(utt, cap, label);
        describe_slider(hwnd, utt, cap);
    } else if (!lstrcmpW(cls, L"SysTabControl32")) {
        describe_tabs(hwnd, utt, cap);
    } else if (!lstrcmpW(cls, L"SysListView32")) {
        describe_listview(hwnd, utt, cap);
    } else if (!lstrcmpW(cls, L"SysTreeView32")) {
        describe_treeview(hwnd, utt, cap);
    } else if (!lstrcmpW(cls, L"Static")) {
        append(utt, cap, text);
        appendw(utt, cap, L"static text");
    } else {
        /* Unknown class: window text is still better than silence. */
        append(utt, cap, text);
    }
}

static void describe_focus(HWND hwnd)
{
    WCHAR utt[1024];

    utt[0] = 0;
    describe_control(hwnd, utt, 1024);
    speak(utt);
}

/* Caret reading in an edit control: left/right/home/end speak the
 * character at the caret, up/down/page keys speak the caret's line. The
 * whole text comes over via WM_GETTEXT and is sliced locally (EM_GETLINE
 * would need remote memory; EM_GETSEL's packed return caps us at 64k
 * characters of document, fine for dialogs and prototype use). */
static void describe_caret(HWND hwnd, UINT vk, WCHAR *utt, size_t cap)
{
    static WCHAR text[4096];
    WCHAR out[512];
    DWORD_PTR sel = 0, line = 0, idx = 0, llen = 0;
    UINT caret;
    int len, n;

    SendMessageTimeoutW(hwnd, EM_GETSEL, 0, 0, SMTO_ABORTIFHUNG, 200, &sel);
    caret = LOWORD(sel);
    if (!SendMessageTimeoutW(hwnd, WM_GETTEXT, 4096, (LPARAM)text,
                             SMTO_ABORTIFHUNG, 200, &llen))
        return;
    len = lstrlenW(text);

    switch (vk) {
    case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT:
        SendMessageTimeoutW(hwnd, EM_LINEFROMCHAR, (WPARAM)-1, 0,
                            SMTO_ABORTIFHUNG, 200, &line);
        SendMessageTimeoutW(hwnd, EM_LINEINDEX, line, 0,
                            SMTO_ABORTIFHUNG, 200, &idx);
        SendMessageTimeoutW(hwnd, EM_LINELENGTH, idx, 0,
                            SMTO_ABORTIFHUNG, 200, &llen);
        if ((LONG_PTR)idx < 0 || idx > (DWORD_PTR)len)
            return;
        n = (int)llen;
        if (n > 500)
            n = 500;
        /* WM_GETTEXT above truncated at 4096 chars, but EM_LINELENGTH
         * describes the full document — clamp to what the buffer holds. */
        if ((int)idx + n > len)
            n = len - (int)idx;
        if (!n) {
            append(utt, cap, L"blank");
            return;
        }
        memcpy(out, text + idx, n * sizeof(WCHAR));
        out[n] = 0;
        append(utt, cap, out);
        return;
    default: /* left, right, home, end: character at the caret */
        if ((int)caret >= len) {
            append(utt, cap, L"blank");
            return;
        }
        if (text[caret] == L'\r' || text[caret] == L'\n')
            append(utt, cap, L"new line");
        else if (text[caret] == L' ')
            append(utt, cap, L"space");
        else if (text[caret] == L'\t')
            append(utt, cap, L"tab");
        else {
            out[0] = text[caret];
            out[1] = 0;
            append(utt, cap, out);
        }
        return;
    }
}

/* After a navigation key, the focused control's selection or caret has
 * moved but Wine's controls don't reliably fire item-level WinEvents —
 * re-read the current item/character briefly (no role/label repetition). */
static void describe_current_item(HWND hwnd, UINT vk)
{
    WCHAR cls[64], pcls[64], utt[REMOTE_TEXT_MAX + 64];
    WCHAR item[REMOTE_TEXT_MAX], pos[64];
    DWORD_PTR focused = (DWORD_PTR)-1, count = 0, len = 0;
    HWND parent;
    int expanded, children, level;

    utt[0] = 0;
    if (!GetClassNameW(hwnd, cls, 64))
        return;

    if (!lstrcmpW(cls, L"SysListView32")) {
        SendMessageTimeoutW(hwnd, LVM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 200, &count);
        SendMessageTimeoutW(hwnd, LVM_GETNEXTITEM, (WPARAM)-1,
                            MAKELPARAM(LVNI_FOCUSED, 0), SMTO_ABORTIFHUNG, 200, &focused);
        if ((LONG_PTR)focused < 0)
            return;
        if (lv_item_text(hwnd, (int)focused, item, REMOTE_TEXT_MAX)) {
            tidy(item);
            append(utt, sizeof(utt) / sizeof(WCHAR), item);
        }
        wsprintfW(pos, L"%ld of %ld", (LONG)focused + 1, (LONG)count);
        append(utt, sizeof(utt) / sizeof(WCHAR), pos);
    } else if (!lstrcmpW(cls, L"SysTreeView32")) {
        if (!tv_caret_text(hwnd, item, REMOTE_TEXT_MAX, &expanded, &children, &level))
            return;
        tidy(item);
        append(utt, sizeof(utt) / sizeof(WCHAR), item);
        if (children)
            appendw(utt, sizeof(utt) / sizeof(WCHAR),
                    expanded ? L"expanded" : L"collapsed");
    } else if (!lstrcmpW(cls, L"Edit") || !lstrcmpW(cls, L"RICHEDIT50W") ||
               !lstrcmpW(cls, L"RichEdit20W") || !lstrcmpW(cls, L"RichEdit20A")) {
        /* A combo's selection field is an Edit child: arrowing the combo
         * moves the selection, so read the combo's text, not the caret. */
        parent = GetAncestor(hwnd, GA_PARENT);
        pcls[0] = 0;
        if (parent)
            GetClassNameW(parent, pcls, 64);
        if (!lstrcmpW(pcls, L"ComboBox") || !lstrcmpW(pcls, L"ComboBoxEx32")) {
            if (get_text(parent, item, REMOTE_TEXT_MAX)) {
                tidy(item);
                append(utt, sizeof(utt) / sizeof(WCHAR), item);
            }
        } else {
            describe_caret(hwnd, vk, utt, sizeof(utt) / sizeof(WCHAR));
        }
    } else if (!lstrcmpW(cls, L"ListBox") || !lstrcmpW(cls, L"ComboLBox")) {
        SendMessageTimeoutW(hwnd, LB_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 200, &focused);
        if ((LONG_PTR)focused < 0)
            return;
        SendMessageTimeoutW(hwnd, LB_GETTEXTLEN, focused, 0, SMTO_ABORTIFHUNG, 200, &len);
        if ((LONG_PTR)len < 0 || len >= REMOTE_TEXT_MAX)
            return;
        if (SendMessageTimeoutW(hwnd, LB_GETTEXT, focused, (LPARAM)item,
                                SMTO_ABORTIFHUNG, 200, &len) && item[0]) {
            tidy(item);
            append(utt, sizeof(utt) / sizeof(WCHAR), item);
        }
    } else if (!lstrcmpW(cls, L"ComboBox") || !lstrcmpW(cls, L"ComboBoxEx32")) {
        if (get_text(hwnd, item, REMOTE_TEXT_MAX)) {
            tidy(item);
            append(utt, sizeof(utt) / sizeof(WCHAR), item);
        }
    } else {
        return; /* not a list-family control; focus events cover the rest */
    }
    speak(utt);
}

/* Popup/menu-bar item focus: hwnd is the menu window (or the frame for the
 * bar); MN_GETHMENU crosses processes, then GetMenuString reads the item. */
#ifndef MN_GETHMENU
#define MN_GETHMENU 0x01E1
#endif
static void describe_menu(HWND hwnd, LONG idChild)
{
    DWORD_PTR hmenu = 0;
    WCHAR item[256], utt[300];

    SendMessageTimeoutW(hwnd, MN_GETHMENU, 0, 0, SMTO_ABORTIFHUNG, 200, &hmenu);
    if (!hmenu || idChild < 1)
        return;
    if (!GetMenuStringW((HMENU)hmenu, idChild - 1, item, 256, MF_BYPOSITION) || !item[0])
        return;
    tidy(item);
    wsprintfW(utt, L"%s menu item", item);
    speak(utt);
}

/* ---- keyboard echo ----
 *
 * A low-level keyboard hook sees every key headed for a Wine window (its
 * scope is the prefix: Wine only delivers LL hooks while a Wine app has
 * input focus, so the Linux desktop stays private). The hook must return
 * fast — input delivery blocks on it — so it only translates the key and
 * posts it to the main thread, where the RPC speech round-trip happens. */

#define WMAPP_CHAR    (WM_APP + 1) /* wParam: WCHAR to echo */
#define WMAPP_LISTKEY (WM_APP + 3) /* navigation key: re-read list item */

static DWORD main_tid;
static HWND g_focus; /* focused control, updated from focus events */

/* Is the currently focused control a text field we should echo into?
 * Password and read-only edits are excluded. */
static int focus_is_edit(void)
{
    WCHAR cls[64];
    LONG_PTR style;

    if (!g_focus || !IsWindow(g_focus))
        return 0;
    if (!GetClassNameW(g_focus, cls, 64))
        return 0;
    if (lstrcmpW(cls, L"Edit") && lstrcmpW(cls, L"RICHEDIT50W") &&
        lstrcmpW(cls, L"RichEdit20W") && lstrcmpW(cls, L"RichEdit20A"))
        return 0;
    style = GetWindowLongPtrW(g_focus, GWL_STYLE);
    return !(style & (ES_PASSWORD | ES_READONLY));
}

/* The graphic character backspace/delete is about to remove from the
 * focused edit — read before the app processes the key, so deletion can
 * be echoed like typing. Returns 0 for whitespace, a selection, or the
 * document edge (nothing worth speaking). */
static WCHAR edit_deletion_char(UINT vk)
{
    static WCHAR text[4096];
    DWORD_PTR sel = 0, got = 0;
    UINT start, end;
    int len, pos;

    if (!SendMessageTimeoutW(g_focus, EM_GETSEL, 0, 0, SMTO_ABORTIFHUNG, 50, &sel))
        return 0;
    start = LOWORD(sel);
    end = HIWORD(sel);
    if (start != end) /* a selection is replaced/removed as a block */
        return 0;
    pos = (vk == VK_BACK) ? (int)start - 1 : (int)start;
    if (pos < 0)
        return 0;
    if (!SendMessageTimeoutW(g_focus, WM_GETTEXT, 4096, (LPARAM)text,
                             SMTO_ABORTIFHUNG, 50, &got))
        return 0;
    len = lstrlenW(text);
    if (pos >= len || text[pos] <= L' ')
        return 0;
    return text[pos];
}

static LRESULT CALLBACK kbd_proc(int code, WPARAM wp, LPARAM lp)
{
    const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
    BYTE state[256] = {0};
    WCHAR out[8], del;
    int ctrl, altgr, n, i;

    if (code != HC_ACTION || (wp != WM_KEYDOWN && wp != WM_SYSKEYDOWN))
        return CallNextHookEx(NULL, code, wp, lp);

    switch (k->vkCode) {
    case VK_UP: case VK_DOWN: case VK_LEFT: case VK_RIGHT:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        PostThreadMessageW(main_tid, WMAPP_LISTKEY, k->vkCode, 0);
        goto out;
    case VK_BACK: case VK_DELETE:
        /* Echo the character being deleted (edits only) — read now, before
         * the app removes it. Everything else stays silent. */
        if (focus_is_edit()) {
            del = edit_deletion_char(k->vkCode);
            if (del)
                PostThreadMessageW(main_tid, WMAPP_CHAR, del, 0);
        }
        goto out;
    }

    /* Character echo, edit fields only. Skip chorded shortcuts; AltGr
     * (right alt) is a character key on the user's Polish layout. */
    if (!focus_is_edit())
        goto out;
    ctrl = GetAsyncKeyState(VK_CONTROL) < 0;
    altgr = GetAsyncKeyState(VK_RMENU) < 0;
    if (GetAsyncKeyState(VK_LWIN) < 0 || GetAsyncKeyState(VK_RWIN) < 0)
        goto out;
    if ((ctrl && !altgr) || (GetAsyncKeyState(VK_LMENU) < 0 && !altgr))
        goto out;
    if (GetAsyncKeyState(VK_SHIFT) < 0)
        state[VK_SHIFT] = 0x80;
    state[VK_CAPITAL] = (BYTE)(GetKeyState(VK_CAPITAL) & 1);
    if (altgr)
        state[VK_CONTROL] = state[VK_MENU] = 0x80;

    /* Own-thread layout: Wine can't fetch a foreign thread's layout, and
     * the prefix shares one keyboard config anyway. */
    n = ToUnicodeEx(k->vkCode, k->scanCode, state, out, 8, 0,
                    GetKeyboardLayout(0));
    for (i = 0; i < n; i++)
        if (out[i] > L' ') /* graphic characters only; space/control silent */
            PostThreadMessageW(main_tid, WMAPP_CHAR, out[i], 0);
out:
    return CallNextHookEx(NULL, code, wp, lp);
}

/* ---- events ---- */

/* g_focus: focused control as seen by our own focus events —
 * GetGUIThreadInfo can't look into other processes under Wine, so this is
 * the reader's only reliable notion of "where the user is". */

static HWND last_hwnd;   /* last control announced, for dedup */
static DWORD last_tick;

/* First visible Static child with text = the window's description line
 * (message box text, wizard blurb). Dialog convention, good enough. */
struct desc_find { WCHAR *buf; int cap; };

static BOOL CALLBACK desc_cb(HWND child, LPARAM lp)
{
    struct desc_find *d = (struct desc_find *)lp;
    WCHAR cls[64];

    if (!IsWindowVisible(child))
        return TRUE;
    if (!GetClassNameW(child, cls, 64) || lstrcmpW(cls, L"Static"))
        return TRUE;
    if (!get_text(child, d->buf, d->cap))
        return TRUE;
    return FALSE;
}

/* Foreground change: title role, then the description text, then the
 * focused control, as one utterance ("Confirm dialog, Save changes?,
 * OK button"). */
static void describe_window(HWND hwnd)
{
    WCHAR title[512], cls[64], desc[512], utt[2048];
    struct desc_find df = { desc, 512 };

    if (!get_text(hwnd, title, 512))
        return;
    tidy(title);
    GetClassNameW(hwnd, cls, 64);
    utt[0] = 0;
    append(utt, 2048, title);
    appendw(utt, 2048, lstrcmpW(cls, L"#32770") ? L"window" : L"dialog");

    desc[0] = 0;
    EnumChildWindows(hwnd, desc_cb, (LPARAM)&df);
    if (desc[0] && lstrcmpW(desc, title)) {
        tidy(desc);
        append(utt, 2048, desc);
    }

    /* Fold the focused control into the same utterance and suppress its
     * separate announcement on either side of this one. */
    if (g_focus && IsWindow(g_focus) &&
        GetAncestor(g_focus, GA_ROOT) == hwnd) {
        WCHAR ctl[1024];

        ctl[0] = 0;
        describe_control(g_focus, ctl, 1024);
        append(utt, 2048, ctl);
        last_hwnd = g_focus;
        last_tick = GetTickCount();
    } else {
        last_hwnd = NULL; /* announce the focus event when it lands */
    }
    speak(utt);
}

static void CALLBACK on_event(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
                              LONG idObject, LONG idChild,
                              DWORD thread, DWORD time)
{
    DWORD pid = 0;

    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid || pid == own_pid)
        return;

    switch (event) {
    case EVENT_SYSTEM_FOREGROUND:
        describe_window(hwnd);
        return;
    case EVENT_OBJECT_FOCUS:
        if (idObject == OBJID_MENU || idObject == OBJID_SYSMENU) {
            describe_menu(hwnd, idChild);
            return;
        }
        if (idObject != OBJID_CLIENT && idObject != OBJID_WINDOW)
            return;
        /* Wine re-fires focus on the same control during window switches;
         * one echo per control per half second is plenty. */
        g_focus = hwnd;
        if (hwnd == last_hwnd && GetTickCount() - last_tick < 500)
            return;
        last_hwnd = hwnd;
        last_tick = GetTickCount();
        describe_focus(hwnd);
        return;
    }
}

/* Installs the hooks and runs the message loop on the calling (main)
 * thread; blocks until the process exits. The singleton and speech-layer
 * init live in main.c, which calls this last. */
int a11y_reader_run(void)
{
    static const struct { DWORD lo, hi; } ranges[] = {
        { EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND },
        { EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS },
    };
    HWINEVENTHOOK hooks[2];
    HHOOK kbd;
    UINT_PTR list_timer = 0;
    UINT pending_vk = 0;
    MSG msg;
    size_t i;

    own_pid = GetCurrentProcessId();
    main_tid = GetCurrentThreadId();
    for (i = 0; i < 2; i++) {
        hooks[i] = SetWinEventHook(ranges[i].lo, ranges[i].hi, NULL, on_event,
                                   0, 0, WINEVENT_OUTOFCONTEXT);
        if (!hooks[i]) {
            fprintf(stderr, "wine-a11y: SetWinEventHook failed\n");
            return 1;
        }
    }
    kbd = SetWindowsHookExW(WH_KEYBOARD_LL, kbd_proc, GetModuleHandleW(NULL), 0);
    if (!kbd)
        fprintf(stderr, "wine-a11y: no keyboard hook, typing echo off\n");
    /* Own the NVDA marker window on this thread, so the loop below pumps it.
     * Lets Tolk-style detectors (FindWindowW) see NVDA as present. */
    if (!a11y_nvda_window_create())
        fprintf(stderr, "wine-a11y: no NVDA marker window; "
                        "screen-reader detection may fail\n");
    fprintf(stderr, "wine-a11y: reading prefix (pid %lu)\n",
            (unsigned long)own_pid);
    speak(L"wine accessibility on");

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!msg.hwnd) {
            if (msg.message == WMAPP_CHAR) {
                WCHAR s[2] = { (WCHAR)msg.wParam, 0 };
                /* Already gated to editable, non-password fields in the
                 * hook; the character is spoken as-is (typed or deleted). */
                speak(s);
                continue;
            }
            if (msg.message == WMAPP_LISTKEY) {
                /* Debounce: read once after the selection settles. */
                pending_vk = (UINT)msg.wParam;
                if (list_timer)
                    KillTimer(NULL, list_timer);
                list_timer = SetTimer(NULL, 0, 60, NULL);
                continue;
            }
            if (msg.message == WM_TIMER && list_timer &&
                msg.wParam == list_timer) {
                KillTimer(NULL, list_timer);
                list_timer = 0;
                if (g_focus && IsWindow(g_focus))
                    describe_current_item(g_focus, pending_vk);
                continue;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
