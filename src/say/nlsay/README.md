# Vendored NLSay

These files are copied from the CJ project's `Base/Data/Say` implementation so
turbo-agent can build the script runtime without linking the larger CJ Base
library.

- `NLSay.h/.cc`, `NLSayValue.h`, `NLSayEnvironment.*`, `NLSayEnvExpr.*`,
  `NLSayDef.h`, `NLSayEnvExt.h`, `NLSayFunc.h` are the original interpreter
  sources.
- The only build adaptation is `src/say/compat/`, which supplies the small
  `Base/Inc/NLBaseInc.h`, `CStr`, `CUTF8`, `MSConsole` and json include surface
  those headers expect.
- `ta-say` is compiled as C++20 because NLSay uses coroutines, concepts and
  `std::format`.
