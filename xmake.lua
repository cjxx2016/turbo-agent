add_rules("mode.debug", "mode.release")

set_languages("c++17")

if is_plat("windows") then
    add_cxxflags("/utf-8", "/EHsc", "/Zc:__cplusplus", {force = true})
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN", "_CRT_SECURE_NO_WARNINGS")
end

target("turbo-agent")
    set_kind("binary")
    add_files("src/**.cpp")
    remove_files("src/model_download.cpp")
    if is_plat("windows") then
        add_syslinks("winhttp", "shell32", "ole32", "gdiplus", "gdi32", "user32")
    end

-- renderer-independent unit tests (xmake build ui-tests)
target("ui-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/ui_tests.cpp")
    add_files("src/ui/text.cpp", "src/ui/line_editor.cpp", "src/ui/keys.cpp", "src/ui/log_tail.cpp")
    add_includedirs("src")

-- deterministic safety policy tests (xmake build policy-tests)
target("policy-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/policy_tests.cpp", "src/policy.cpp")
    add_includedirs("src")

-- network/tool smoke tests (not part of the default build)
target("tools-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/tools_tests.cpp", "src/tools.cpp", "src/http.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp")
    end

target("diff-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/diff_tests.cpp", "src/diff.cpp")
    add_includedirs("src")

-- local mock-server integration tests for display-only fast previews
target("fast-preview-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/fast_preview_tests.cpp")
    add_files("src/agent.cpp", "src/harness2.cpp", "src/context.cpp",
              "src/http.cpp", "src/tools.cpp", "src/diff.cpp", "src/policy.cpp",
              "src/prompts.cpp", "src/screenshot.cpp", "src/image.cpp",
              "src/plain_observer.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp", "gdiplus", "gdi32", "user32")
    end

-- independent context/session store tests (xmake build context-tests)
target("context-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/context_tests.cpp", "src/context.cpp", "src/tools.cpp", "src/http.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp")
    end

-- native ModelScope downloader used by start-agent.bat
target("model-download")
    set_kind("binary")
    add_files("src/model_download.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp")
    end
