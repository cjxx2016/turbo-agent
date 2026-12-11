#pragma once

#include "Base/Inc/NLBaseInc.h"
#include "Base/Data/String/StringCont.h"

class CUTF8 {
public:
    static std::wstring UTF8ToUTF16(const std::string& value) {
        return CStr::WStr(value);
    }
    static std::string UTF16ToUTF8(const std::wstring& value) {
        return CStr::Str(value);
    }
    static bool IsUTF8(const std::string&) { return true; }
};
