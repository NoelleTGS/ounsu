/*
 * The console's software keyboard (ABI 10): the system's own keyboard applet, full screen over the program.
 *
 * swkbdShow blocks the calling thread until the user is done, while the program's other threads keep running, so the
 * program calls this from a thread that may wait. The text itself is never logged (it can be a password).
 */
#include <switch.h>

#include "lx_host.h"

#define MAX_CHARS 500 /* the applet's own limit */

int lx_keyboard_show(const struct lx_keyboard *req, char *out, uint32_t out_size) {
    SwkbdConfig kbd;
    if (!out || !out_size) return -LX_EINVAL;
    out[0] = 0;
    Result rc = swkbdCreate(&kbd, 0);
    if (R_FAILED(rc)) {
        lx_logf("lx-keyboard: swkbdCreate: 0x%x", rc);
        return -LX_EIO;
    }
    if (req->flags & LX_KEYBOARD_PASSWORD) swkbdConfigMakePresetPassword(&kbd);
    else swkbdConfigMakePresetDefault(&kbd);

    int numbers = (req->flags & (LX_KEYBOARD_NUMBER | LX_KEYBOARD_DECIMAL)) != 0;
    if (numbers) {
        swkbdConfigSetType(&kbd, SwkbdType_NumPad);
        swkbdConfigSetLeftOptionalSymbolKey(&kbd, "-");
        if (req->flags & LX_KEYBOARD_DECIMAL) swkbdConfigSetRightOptionalSymbolKey(&kbd, ".");
    } else if (req->flags & LX_KEYBOARD_LATIN) {
        swkbdConfigSetType(&kbd, SwkbdType_QWERTY);
    } else {
        swkbdConfigSetType(&kbd, SwkbdType_Normal); /* with the console's other languages */
    }
    swkbdConfigSetInitialCursorPos(&kbd, 1); /* at the end */
    swkbdConfigSetReturnButtonFlag(&kbd, 0); /* one line */
    swkbdConfigSetBlurBackground(&kbd, 1);
    swkbdConfigSetStringLenMax(&kbd, req->max_chars && req->max_chars < MAX_CHARS ? req->max_chars : MAX_CHARS);
    if (req->title && *req->title) {
        swkbdConfigSetHeaderText(&kbd, req->title);
        swkbdConfigSetGuideText(&kbd, req->title);
    }
    if (req->initial && *req->initial) swkbdConfigSetInitialText(&kbd, req->initial);

    rc = swkbdShow(&kbd, out, out_size);
    swkbdClose(&kbd);
    if (R_FAILED(rc)) {
        out[0] = 0;
        /* What libnx returns when the applet ends without a text: cancelled. */
        if (rc == MAKERESULT(Module_Libnx, LibnxError_LibAppletBadExit)) {
            lx_logf("lx-keyboard: cancelled");
            return 0;
        }
        lx_logf("lx-keyboard: swkbdShow: 0x%x", rc);
        return -LX_EIO;
    }
    lx_logf("lx-keyboard: done");
    return 1;
}
