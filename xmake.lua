add_rules("mode.debug", "mode.release")

set_languages("c++17")

if is_plat("windows") then
    add_cxxflags("/utf-8", "/EHsc", "/Zc:__cplusplus", {force = true})
    add_defines("NOMINMAX", "WIN32_LEAN_AND_MEAN", "_CRT_SECURE_NO_WARNINGS")
end

-- Kernel contracts and event routing. This library deliberately does not link
-- the UI, HTTP client, tools or the concrete Agent.
-- Vendored NLSay interpreter (BluePrint-style script runtime). It is compiled
-- as C++20 in its own static library so the existing C++17 shell is unaffected.
target("ta-say")
    set_kind("static")
    set_languages("c++20")
    add_files("src/say/nlsay/*.cc", "src/say/say_runtime.cpp")
    add_includedirs("src/say/nlsay", "src/say/compat", "src")

target("ta-core")
    set_kind("static")
    add_files("src/core/*.cpp")
    add_includedirs("src")

-- Semantic events -> shell-independent read model.
target("ta-presentation")
    set_kind("static")
    add_files("src/presentation/*.cpp")
    add_deps("ta-core")
    add_includedirs("src")

-- Flow interfaces and the first single-agent flow.
target("ta-orchestration")
    set_kind("static")
    add_files("src/orchestration/*.cpp")
    add_deps("ta-core")
    add_includedirs("src")

-- Execution adapters: agent sessions, slot pool, local/process/http slots.
-- Static library so the orchestration layer cannot accidentally include them.
target("ta-runtime")
    set_kind("static")
    add_files("src/runtime/*.cpp")
    add_deps("ta-core")
    add_includedirs("src")

-- Structured git/worktree transactions.
target("ta-workspace")
    set_kind("static")
    add_files("src/workspace/*.cpp")
    add_deps("ta-core")
    add_includedirs("src")

-- Generic durable run state / event journal / lock.
target("ta-persistence")
    set_kind("static")
    add_files("src/persistence/*.cpp")
    add_deps("ta-core")
    add_includedirs("src")

target("turbo-agent")
    set_kind("binary")
    add_files("src/**.cpp")
    remove_files("src/model_download.cpp")
    -- core/presentation/orchestration are linked as libraries so their
    -- dependency boundary is enforced by the build, not by convention.
    remove_files("src/core/event_bus.cpp", "src/core/endpoint_registry.cpp",
                 "src/core/structured_output.cpp",
                 "src/presentation/transcript_projection.cpp",
                 "src/presentation/plain_view.cpp",
                 "src/presentation/event_json.cpp",
                 "src/presentation/event_log.cpp",
                 "src/presentation/artifact_store.cpp",
                 "src/orchestration/single_agent_flow.cpp",
                 "src/orchestration/agent_step_executor.cpp",
                 "src/orchestration/flow_engine.cpp",
                 "src/orchestration/task_group.cpp",
                 "src/runtime/agent_session.cpp",
                 "src/runtime/http_agent_endpoint.cpp",
                 "src/runtime/legacy_observer_adapter.cpp",
                 "src/runtime/local_agent_endpoint.cpp",
                 "src/runtime/local_slot.cpp",
                 "src/runtime/pool_task_runner.cpp",
                 "src/runtime/process_agent_endpoint.cpp",
                 "src/runtime/slot_pool.cpp",
                 "src/runtime/slot_manager.cpp",
                 "src/runtime/endpoint_config.cpp",
                 "src/workspace/git_repo.cpp",
                 "src/workspace/workspace_manager.cpp",
                 "src/persistence/run_state_store.cpp",
                 "src/say/say_runtime.cpp")
    add_deps("ta-core", "ta-presentation", "ta-orchestration",
             "ta-runtime", "ta-workspace", "ta-persistence", "ta-say")
    if is_plat("windows") then
        add_syslinks("winhttp", "shell32", "ole32", "gdiplus", "gdi32",
                     "user32", "ws2_32")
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

-- end-to-end shell execution seam: FlowTaskExecutor -> flow -> local endpoint
target("flow-executor-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/flow_task_executor_tests.cpp",
              "src/app/task_executor.cpp",
              "src/runtime/local_agent_endpoint.cpp",
              "src/runtime/legacy_observer_adapter.cpp",
              "src/agent.cpp", "src/agent_chat.cpp", "src/agent_fast.cpp",
              "src/agent_harness.cpp", "src/agent_util.cpp",
              "src/agent_tools.cpp", "src/agent_task.cpp",
              "src/harness2.cpp", "src/harness2_support.cpp", "src/context.cpp",
              "src/http.cpp", "src/tools.cpp", "src/diff.cpp", "src/policy.cpp",
              "src/prompts.cpp", "src/screenshot.cpp", "src/image.cpp",
              "src/plain_observer.cpp")
    add_deps("ta-core", "ta-presentation", "ta-orchestration")
    add_includedirs("src", "tests")
    if is_plat("windows") then
        add_syslinks("winhttp", "gdiplus", "gdi32", "user32", "ws2_32")
    end

-- local mock-server integration tests for display-only fast previews
target("fast-preview-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/fast_preview_tests.cpp")
    add_files("src/agent.cpp", "src/agent_chat.cpp", "src/agent_fast.cpp",
              "src/agent_harness.cpp", "src/agent_util.cpp",
              "src/agent_tools.cpp", "src/agent_task.cpp",
              "src/harness2.cpp", "src/harness2_support.cpp", "src/context.cpp",
              "src/http.cpp", "src/tools.cpp", "src/diff.cpp", "src/policy.cpp",
              "src/prompts.cpp", "src/screenshot.cpp", "src/image.cpp",
              "src/plain_observer.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp", "gdiplus", "gdi32", "user32")
    end

-- core contracts, event bus and projection tests (no model/console required)
target("core-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/core_tests.cpp")
    add_deps("ta-core", "ta-presentation")
    add_includedirs("src", "tests")

-- dependency-direction guard: kernel/presentation/orchestration may not
-- include the concrete Agent, policy, HTTP client or UI; the shell may not
-- include policy.h/agent.h from its approval surface.
target("arch-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/arch_tests.cpp")
    add_defines("TA_SRC_DIR=\"" .. os.projectdir():gsub("\\", "/") .. "/src\"")

-- shell-independent ViewModel consumer tests
target("plain-view-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/plain_view_tests.cpp")
    add_deps("ta-core", "ta-presentation")
    add_includedirs("src", "tests")

target("process-test-helper")
    set_kind("binary")
    set_default(false)
    add_files("tests/process_helper.cpp")
    add_includedirs("src")

-- independent CLI agent endpoint tests
target("process-endpoint-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/process_endpoint_tests.cpp",
              "src/runtime/process_agent_endpoint.cpp",
              "src/tools.cpp", "src/http.cpp")
    add_deps("ta-core", "process-test-helper")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp")
    end

-- EventLog / ArtifactStore tests
target("observability-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/observability_tests.cpp")
    add_deps("ta-core", "ta-presentation")
    add_includedirs("src", "tests")

-- remote HTTP agent endpoint tests
target("http-agent-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/http_agent_tests.cpp", "src/runtime/http_agent_endpoint.cpp")
    add_deps("ta-core")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("ws2_32")
    end

-- git worktree lifecycle tests
target("workspace-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/workspace_tests.cpp", "src/workspace/workspace_manager.cpp",
              "src/tools.cpp", "src/http.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp")
    end

-- Say script runtime: NLSay interpreter + slot/agent flow facade
target("say-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/say_tests.cpp", "src/app/say_task_executor.cpp",
              "src/app/say_duel_service.cpp", "src/app/duel_project.cpp",
              "src/app/blueprint.cpp", "src/app/requirement_store.cpp",
              "src/runtime/slot_manager.cpp",
              "src/tools.cpp", "src/http.cpp")
    add_deps("ta-say", "ta-workspace")
    add_includedirs("src", "tests")
    if is_plat("windows") then
        add_syslinks("winhttp", "ws2_32")
    end

-- end-to-end duel: real local Agent slots (yolo), git worktrees/merge/CAS,
-- scripted assistant + three developers, mock model server
target("duel-agent-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/duel_agent_tests.cpp",
              "src/app/local_agent_slot.cpp",
              "src/app/duel_project.cpp",
              "src/app/say_duel_service.cpp",
              "src/app/say_duel_runtime.cpp",
              "src/app/mode_task_executor.cpp",
              "src/app/blueprint.cpp", "src/app/requirement_store.cpp",
              "src/runtime/agent_session.cpp",
              "src/runtime/slot_manager.cpp",
              "src/runtime/endpoint_config.cpp",
              "src/app/endpoint_runtime.cpp",
              "src/server_control.cpp",
              "src/context.cpp", "src/context/store.cpp",
              "src/agent.cpp", "src/agent_chat.cpp", "src/agent_fast.cpp",
              "src/agent_harness.cpp", "src/agent_util.cpp",
              "src/agent_tools.cpp", "src/agent_task.cpp",
              "src/harness2.cpp", "src/harness2_support.cpp",
              "src/diff.cpp", "src/policy.cpp", "src/prompts.cpp",
              "src/screenshot.cpp", "src/image.cpp", "src/plain_observer.cpp",
              "src/tools.cpp", "src/http.cpp")
    add_deps("ta-core", "ta-say", "ta-workspace")
    add_includedirs("src", "tests")
    if is_plat("windows") then
        add_syslinks("winhttp", "gdiplus", "gdi32", "user32", "ws2_32")
    end

-- framework seams: structured output, slot leases, task fan-out, sessions,
-- git transactions, durable state and tool policy (no model server needed)
target("framework-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/framework_tests.cpp",
              "src/app/framework_runtime.cpp",
              "src/tools.cpp", "src/http.cpp",
              "src/context.cpp", "src/context/store.cpp",
              "src/agent.cpp", "src/agent_chat.cpp", "src/agent_fast.cpp",
              "src/agent_harness.cpp", "src/agent_util.cpp",
              "src/agent_tools.cpp", "src/agent_task.cpp",
              "src/harness2.cpp", "src/harness2_support.cpp",
              "src/diff.cpp", "src/policy.cpp", "src/prompts.cpp",
              "src/screenshot.cpp", "src/image.cpp", "src/plain_observer.cpp")
    add_deps("ta-core", "ta-orchestration", "ta-runtime",
             "ta-workspace", "ta-persistence")
    add_includedirs("src", "tests")
    if is_plat("windows") then
        add_syslinks("winhttp", "gdiplus", "gdi32", "user32", "ws2_32")
    end

-- bounded, streamed budget wrap-up test
target("wrapup-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/wrapup_tests.cpp")
    add_files("src/agent.cpp", "src/agent_chat.cpp", "src/agent_fast.cpp",
              "src/agent_harness.cpp", "src/agent_util.cpp",
              "src/agent_tools.cpp", "src/agent_task.cpp",
              "src/harness2.cpp", "src/harness2_support.cpp", "src/context.cpp",
              "src/http.cpp", "src/tools.cpp", "src/diff.cpp", "src/policy.cpp",
              "src/prompts.cpp", "src/screenshot.cpp", "src/image.cpp",
              "src/plain_observer.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp", "gdiplus", "gdi32", "user32")
    end

-- declarative FlowPlan/FlowEngine tests
target("flow-engine-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/flow_engine_tests.cpp")
    add_deps("ta-core", "ta-orchestration")
    add_includedirs("src", "tests")

-- orchestration/flow tests using the fake endpoint
target("flow-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/flow_tests.cpp")
    add_deps("ta-core", "ta-orchestration")
    add_includedirs("src", "tests")

-- Agent tool loop uses the configured workspace
target("agent-workspace-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/agent_workspace_tests.cpp")
    add_files("src/agent.cpp", "src/agent_chat.cpp", "src/agent_fast.cpp",
              "src/agent_harness.cpp", "src/agent_util.cpp",
              "src/agent_tools.cpp", "src/agent_task.cpp",
              "src/harness2.cpp", "src/harness2_support.cpp", "src/context.cpp",
              "src/http.cpp", "src/tools.cpp", "src/diff.cpp", "src/policy.cpp",
              "src/prompts.cpp", "src/screenshot.cpp", "src/image.cpp",
              "src/plain_observer.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp", "gdiplus", "gdi32", "user32")
    end

-- per-task workspace/cancel/checkpoint isolation
target("tool-context-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/tool_context_tests.cpp", "src/tools.cpp", "src/http.cpp")
    add_includedirs("src")
    if is_plat("windows") then
        add_syslinks("winhttp")
    end

-- legacy AgentObserver -> semantic event bridge tests
target("runtime-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/legacy_observer_tests.cpp",
              "src/runtime/legacy_observer_adapter.cpp")
    add_deps("ta-core")
    add_includedirs("src", "tests")

-- independent context/session store tests (xmake build context-tests)
target("context-tests")
    set_kind("binary")
    set_default(false)
    add_files("tests/context_tests.cpp", "src/context.cpp", "src/context/store.cpp",
              "src/tools.cpp", "src/http.cpp")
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
