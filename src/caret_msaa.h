#pragma once

#include "ime.h"

namespace mushimtip {

// Third caret detection channel: MSAA caret object (OBJID_CARET) of the
// focused window. Covers applications that expose accessibility via MSAA
// but implement neither the system caret nor UIA TextPattern.
// Requires COM to be initialized on the calling thread.
//
// containerRect: optional screen rect the caret must fall inside (with a
// generous margin). Pass the focused UIA element's rect when available —
// it rejects stale/fake caret objects (e.g. Chromium's synthetic caret
// still parked at a previously focused control). When null, the focus
// window's client area on screen is used instead.
bool QueryCaretPosMsaa(CaretPos& caret, const RECT* containerRect);

} // namespace mushimtip
