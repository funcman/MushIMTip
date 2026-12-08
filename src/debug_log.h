#pragma once

namespace mushimtip {

// Opt-in diagnostic logging for caret detection and polling decisions.
// Enabled by setting the environment variable MUSHIMTIP_LOG=1 before the
// process starts; output is appended to %TEMP%\MushIMTip.log.
// With the variable unset (the default) DebugLog compiles down to a cheap
// null check and nothing is written.
void DebugLogInit();
void DebugLog(const wchar_t* fmt, ...);

} // namespace mushimtip
