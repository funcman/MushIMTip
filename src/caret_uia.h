#pragma once

#include "ime.h"

namespace mushimtip {

// What one UI Automation probe produced.
struct UiaProbe {
    CaretPos caret;                     // meaningful when caretFound
    bool     caretFound      = false;   // a plausible caret rect was found
    bool     answered        = false;   // UIA answered at all (focused element obtained)
    bool     sessionBad      = false;   // a COM call failed hard; caller should drop the cache
    RECT     focusedRect{};             // screen rect of the focused UIA element
    bool     focusedRectKnown = false;
};

// Fallback caret detection via UI Automation TextPattern(2), with a cached
// focus session: the focused element and its text pattern are re-fetched only
// when focus actually changed (UIA focus-changed events, foreground switches)
// or the session went stale, instead of on every poll tick. Each caret query
// then costs two cross-process calls instead of four to six, which matters a
// lot for Chromium/Electron apps whose accessibility provider is expensive.
// Requires COM to be initialized on the calling thread.
bool QueryCaretPosUia(UiaProbe& probe);

// Drops the cached focus session. Called when the foreground app changed,
// as a synchronous complement to the (slightly asynchronous) UIA focus
// events, and after hard COM failures.
void InvalidateUiaSession();

} // namespace mushimtip
