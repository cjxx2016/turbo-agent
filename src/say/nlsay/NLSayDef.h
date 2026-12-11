#pragma once

#include "NLSayEnvExpr.h"

// ==================== 宏定义 ====================
// #define START \
//     NL::g_builder = new NL::ScriptBuilder();

// 在下面处理
// #define END \
//     NL::Cur()->endBlock();

#define START() \
    NL::g_builder = new NL::ScriptBuilder();

// #define START(...) \
//     { \
//         NL::g_builder = new NL::ScriptBuilder(); \
//         NL::g_builder->root->createScope = false; \
//         std::vector<std::string> __start_params = {#__VA_ARGS__}; \
//         if (!__start_params.empty() && !__start_params[0].empty()) { \
//             std::string params_str = #__VA_ARGS__; \
//         } \
//     }

// 更好的START宏实现
#define START_IMPL(name, ...) \
    auto __start_func_##name = std::make_shared<NL::FunctionNode>("__start__"); \
    __start_func_##name->isGlobalMode = true; \
    { \
        std::vector<std::string> params = {#__VA_ARGS__}; \
        for (auto& p : params) { \
            if (!p.empty()) __start_func_##name->addParam(p); \
        } \
    } \
    NL::g_builder = new NL::ScriptBuilder(); \
    NL::g_builder->root = __start_func_##name->body; \
    NL::g_builder->blockStack.clear(); \
    NL::g_builder->blockStack.push_back(__start_func_##name->body);

// 简化版本（推荐使用）
#define BEGIN_SCRIPT \
    NL::g_builder = new NL::ScriptBuilder();

#define END_SCRIPT \
    NL::Cur()->endBlock();

// ==================== 新增：子脚本宏 ====================
#define BEGIN_SUBSCRIPT(name) \
    auto __subscript_##name = std::make_shared<NL::Script>(#name); \
    { \
        auto __prev_builder = NL::g_builder; \
        NL::g_builder = new NL::ScriptBuilder();

#define END_SUBSCRIPT(name1) \
        auto __start_func = std::make_shared<NL::FunctionNode>("__start__"); \
        __start_func->isGlobalMode = true; \
        __start_func->body = NL::g_builder->root; \
        __subscript_##name1->startFunc = __start_func; \
        __subscript_##name1->ctx->defineFunction(__start_func->name, __start_func); \
        delete NL::g_builder; \
        NL::g_builder = __prev_builder; \
    }

#define SUBSCRIPT(name) __subscript_##name

// ==================== Import 宏 ====================
// 导入脚本文件（支持相对和绝对路径）
#define IMPORT(filepath) \
    NL::Cur()->importScript(filepath);

// 导入脚本文件（指定基础目录）
#define IMPORT_FROM(filepath, basedir) \
    NL::Cur()->importScript(filepath, basedir);

// 变量定义和赋值
#define LET(var, ...) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::LetStmt>(#var, NL::ExprWrapper(__VA_ARGS__).expr) \
    );

// 变量引用（简化版本）
#define V(var) \
    NL::ExprWrapper(std::make_shared<NL::VarExpr>(#var))

// IF语句
#define IF(...) \
    { \
        auto ifStmt = std::make_shared<NL::IfStmt>(NL::ExprWrapper(__VA_ARGS__).expr); \
        NL::Cur()->addStatement(ifStmt); \
        NL::Cur()->ifStack.push_back(ifStmt); \
        NL::Cur()->blockStack.push_back(ifStmt->thenBlock); \
        NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::IF_THEN); \
    }

#define ELSE \
    { \
        NL::Cur()->blockStack.pop_back(); \
        NL::Cur()->blockTypeStack.pop_back(); \
        auto ifStmt = NL::Cur()->ifStack.back(); \
        ifStmt->elseBlock = std::make_shared<NL::BlockStmt>(); \
        ifStmt->elseBlock->createScope = true; \
        NL::Cur()->blockStack.push_back(ifStmt->elseBlock); \
        NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::IF_ELSE); \
    }

// 最终推荐方案：为SWITCH专门设计结束宏

// SWITCH开始
#define SWITCH(expr_) \
    { \
        auto switchStmt = std::make_shared<NL::SwitchStmt>(NL::ExprWrapper(expr_).expr); \
        NL::Cur()->addStatement(switchStmt); \
        NL::Cur()->switchStack.push_back(switchStmt); \
    }

// CASE（与原来相同）
#define CASE(value) \
    { \
        /* 结束上一个CASE/DEFAULT块 */ \
        if (!NL::Cur()->blockStack.empty() && \
            !NL::Cur()->blockTypeStack.empty()) { \
            auto lastType = NL::Cur()->blockTypeStack.back(); \
            if (lastType == NL::ScriptBuilder::BlockType::SWITCH_CASE || \
                lastType == NL::ScriptBuilder::BlockType::SWITCH_DEFAULT) { \
                NL::Cur()->blockTypeStack.pop_back(); \
                NL::Cur()->blockStack.pop_back(); \
            } \
        } \
        \
        if (!NL::Cur()->switchStack.empty()) { \
            auto currentSwitch = NL::Cur()->switchStack.back(); \
            auto caseBlock = std::make_shared<NL::BlockStmt>(); \
            caseBlock->createScope = true; \
            currentSwitch->addCase(NL::ExprWrapper(value).expr, caseBlock); \
            NL::Cur()->blockStack.push_back(caseBlock); \
            NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::SWITCH_CASE); \
        } \
    }

// DEFAULT（与原来相同）
#define DEFAULT \
    { \
        /* 结束上一个CASE块 */ \
        if (!NL::Cur()->blockStack.empty() && \
            !NL::Cur()->blockTypeStack.empty()) { \
            auto lastType = NL::Cur()->blockTypeStack.back(); \
            if (lastType == NL::ScriptBuilder::BlockType::SWITCH_CASE) { \
                NL::Cur()->blockTypeStack.pop_back(); \
                NL::Cur()->blockStack.pop_back(); \
            } \
        } \
        \
        if (!NL::Cur()->switchStack.empty()) { \
            auto currentSwitch = NL::Cur()->switchStack.back(); \
            auto defaultBlock = std::make_shared<NL::BlockStmt>(); \
            defaultBlock->createScope = true; \
            currentSwitch->setDefault(defaultBlock); \
            NL::Cur()->blockStack.push_back(defaultBlock); \
            NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::SWITCH_DEFAULT); \
        } \
    }

// 修改通用的END宏，检测SWITCH场景
#define END \
    { \
        /* 检查是否是SWITCH的结束 */ \
        if (!NL::Cur()->blockStack.empty() && \
            !NL::Cur()->blockTypeStack.empty()) { \
            auto type = NL::Cur()->blockTypeStack.back(); \
            \
            if (type == NL::ScriptBuilder::BlockType::SWITCH_CASE || \
                type == NL::ScriptBuilder::BlockType::SWITCH_DEFAULT) { \
                /* 这是SWITCH的END，需要清理最后一个CASE/DEFAULT */ \
                NL::Cur()->blockTypeStack.pop_back(); \
                NL::Cur()->blockStack.pop_back(); \
                \
                /* 弹出SWITCH */ \
                if (!NL::Cur()->switchStack.empty()) { \
                    NL::Cur()->switchStack.pop_back(); \
                } \
            } else { \
                /* 其他类型的END，调用原来的逻辑 */ \
                NL::Cur()->endBlock(); \
            } \
        } else { \
            NL::Cur()->endBlock(); \
        } \
    }


// WHILE循环
#define WHILE(...) \
    { \
        auto whileStmt = std::make_shared<NL::WhileStmt>(NL::ExprWrapper(__VA_ARGS__).expr); \
        NL::Cur()->addStatement(whileStmt); \
        NL::Cur()->whileStack.push_back(whileStmt); \
        NL::Cur()->blockStack.push_back(whileStmt->body); \
        NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::WHILE); \
    }

// FOR循环（C风格）
#define FOR(init, cond, inc) \
    { \
        auto initStmt = std::make_shared<NL::LetStmt>(#init, NL::ExprWrapper(0).expr); \
        auto condExpr = NL::ExprWrapper(cond).expr; \
        auto incStmt = std::make_shared<NL::ExprStmt>(NL::ExprWrapper(inc).expr); \
        auto forStmt = std::make_shared<NL::ForStmt>(initStmt, condExpr, incStmt); \
        NL::Cur()->addStatement(forStmt); \
        NL::Cur()->forStack.push_back(forStmt); \
        NL::Cur()->blockStack.push_back(forStmt->body); \
        NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::FOR); \
    }

// FOR循环简化版
#define FOR_RANGE(var, start, end) \
    { \
        auto initStmt = std::make_shared<NL::LetStmt>(#var, NL::ExprWrapper(start).expr); \
        auto condExpr = NL::ExprWrapper(V(var) < end).expr; \
        auto incExpr = NL::ExprWrapper(V(var) + 1).expr; \
        auto incStmt = std::make_shared<NL::LetStmt>(#var, incExpr); \
        auto forStmt = std::make_shared<NL::ForStmt>(initStmt, condExpr, incStmt); \
        NL::Cur()->addStatement(forStmt); \
        NL::Cur()->forStack.push_back(forStmt); \
        NL::Cur()->blockStack.push_back(forStmt->body); \
        NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::FOR); \
    }

// FOR-IN循环
#define FORIN(var, iterable) \
    { \
        auto forinStmt = std::make_shared<NL::ForInStmt>(#var, NL::ExprWrapper(iterable).expr); \
        NL::Cur()->addStatement(forinStmt); \
        NL::Cur()->forinStack.push_back(forinStmt); \
        NL::Cur()->blockStack.push_back(forinStmt->body); \
        NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::FORIN); \
    }

// 函数定义
#define FUNC(name) \
    { \
        auto func = std::make_shared<NL::FunctionNode>(#name); \
        NL::Cur()->addStatement(func); \
        NL::Cur()->funcStack.push_back(func); \
        NL::Cur()->blockStack.push_back(func->body); \
        NL::Cur()->blockTypeStack.push_back(NL::ScriptBuilder::BlockType::FUNCTION); \
    }

// 函数参数
#define P(param) \
    if (!NL::Cur()->funcStack.empty()) { \
        NL::Cur()->funcStack.back()->addParam(#param); \
    }

// ==================== 调用系统 ====================

// CALL - 脚本函数调用（保持原有功能）
// 用法:
//   LET(result, CALL(myFunc, arg1, arg2))      - 调用脚本函数并保存返回值
//   CALL(myFunc, arg1, arg2)                   - 调用脚本函数（返回值被忽略）
#define CALL(func, ...) \
    NL::SmartExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        auto callExpr = std::make_shared<NL::CallExpr>(#func); \
        std::vector<NL::ExprWrapper> args = {__VA_ARGS__}; \
        for (auto& arg : args) { \
            callExpr->addArg(arg.expr); \
        } \
        return callExpr; \
    }())

    
// DO - 执行表达式作为语句（替代之前的EXEC）
// 用法:
//   DO(ASYNC(MyFunc, args...))                - 执行异步函数
//   DO(ASYNC_MEM(obj, &Class::Method, args...)) - 执行异步成员函数
//   DO(任意表达式)                            - 执行任意ExprWrapper
#define DO(...) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::ExprStmt>(NL::ExprWrapper(__VA_ARGS__).expr) \
    );

// ASYNC - 异步函数调用（静态/全局函数）
// 智能宏：自动适配两种使用场景
// 用法1: LET(result, ASYNC(MyFunc, arg1, arg2))     - 保存返回值（不会重复执行）
// 用法2: ASYNC(MyFunc, arg1, arg2)                  - 仅执行（析构时自动添加为语句）
#define ASYNC(callback, ...) \
    NL::SmartExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        auto asyncExpr = std::make_shared<NL::AsyncCallExpr>(callback); \
        std::vector<NL::ExprWrapper> args = {__VA_ARGS__}; \
        for (auto& arg : args) { \
            asyncExpr->addArg(arg.expr); \
        } \
        return asyncExpr; \
    }())

// ASYNC_MEM - 异步成员函数调用（通过对象和方法指针）
// 智能宏：自动适配两种使用场景
// 用法1: LET(result, ASYNC_MEM(&MyClass::MyMethod, this, arg1, arg2))  - 保存返回值（不会重复执行）
// 用法2: ASYNC_MEM(&MyClass::MyMethod, this, arg1, arg2)               - 仅执行（析构时自动添加为语句）
#define ASYNC_MEM(method, obj, ...) \
    NL::SmartExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        auto asyncExpr = std::make_shared<NL::AsyncCallExpr>(obj, method); \
        std::vector<NL::ExprWrapper> args = {__VA_ARGS__}; \
        for (auto& arg : args) { \
            asyncExpr->addArg(arg.expr); \
        } \
        return asyncExpr; \
    }())


// 返回语句
#define RETURN(...) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::ReturnStmt>(NL::ExprWrapper(__VA_ARGS__).expr) \
    );

// Yield语句 - 用于在脚本函数中实现协程行为
#define YIELD(...) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::YieldStmt>(NL::ExprWrapper(__VA_ARGS__).expr) \
    );

// 控制流
#define BREAK \
    NL::Cur()->addStatement(std::make_shared<NL::BreakStmt>());

#define CONTINUE \
    NL::Cur()->addStatement(std::make_shared<NL::ContinueStmt>());

// 数组字面量
// ARRAY - 创建数组（支持空数组）
// 用法: LET(arr, ARRAY()) 或 LET(arr, ARRAY(1, 2, 3))
#define ARRAY(...) \
    NL::ExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        auto arrExpr = std::make_shared<NL::ArrayLiteralExpr>(); \
        auto add_elements = [&](auto&&... args) { \
            (arrExpr->addElement(NL::ExprWrapper(args).expr), ...); \
        }; \
        add_elements(__VA_ARGS__); \
        return arrExpr; \
    }())

// 数组操作宏
#define ARRAY_SIZE(arr) \
    NL::ExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        return std::make_shared<NL::ArraySizeExpr>(NL::ExprWrapper(arr).expr); \
    }())

#define ARRAY_PUSH(arr, value) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::ArrayPushStmt>(#arr, NL::ExprWrapper(value).expr) \
    );

// 或者更明确的版本
#define ARRAY_GET(arr, index) \
    NL::ExprWrapper(std::make_shared<NL::ArrayAccessExpr>((arr).expr, NL::ExprWrapper(index).expr))    

#define ARRAY_SET(arr, index, value) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::ArraySetStmt>(#arr, NL::ExprWrapper(index).expr, NL::ExprWrapper(value).expr) \
    );

// 映射操作宏
#define MAP_SIZE(map) \
    NL::ExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        return std::make_shared<NL::MapSizeExpr>(NL::ExprWrapper(map).expr); \
    }())

#define MAP_GET(map, key) \
    NL::ExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        return std::make_shared<NL::MapGetExpr>(NL::ExprWrapper(map).expr, key); \
    }())

#define MAP_SET(map, key, value) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::MapSetStmt>(#map, key, NL::ExprWrapper(value).expr) \
    );

#define MAP_HAS(map, key) \
    NL::ExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        return std::make_shared<NL::MapHasExpr>(NL::ExprWrapper(map).expr, key); \
    }())

#define MAP_DELETE(map, key) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::MapDeleteStmt>(#map, key) \
    );

// 创建空映射
#define MAP_NEW \
    NL::ExprWrapper([&]() -> std::shared_ptr<NL::Expression> { \
        return std::make_shared<NL::LiteralExpr>(NL::Value(std::map<std::string, NL::Value>{})); \
    }())
    
// 辅助宏
#define IS(a, b) ((a) == (b))

// PRINT宏 - 用于调试输出
// ==================== PRINT宏 ====================
// PRINT - 打印变量或字符串字面量
// 用法: PRINT(varName) 或 PRINT("literal")
// 注意：对于复杂表达式，请先用LET存储到变量中，再打印
#define PRINT(var) \
    NL::Cur()->addStatement( \
        std::make_shared<NL::PrintStmt>(#var) \
    );    

// ==================== BIND宏 ====================

// BIND - 绑定静态异步函数
// 用法: BIND("funcName", MyAsyncFunction)
#define BIND(name, func) \
    NL::FunctionRegistry::instance().registerAsyncFunction(#name, func);

// BIND_MEM - 绑定成员异步函数
// 用法: BIND_MEM(funcName, &MyClass::MyAsyncMethod, obj)
#define BIND_MEM(name, method, obj) \
    NL::FunctionRegistry::instance().registerAsyncMember(#name, obj, method);

// UNBIND - 移除绑定的函数
// 用法: UNBIND("funcName")
#define UNBIND(name) \
    NL::FunctionRegistry::instance().removeFunction(#name);

// ================================================

// ==================== 环境操作宏 (用于脚本内部) ====================
// 注意: 这些宏在运行时执行，需要包含 NLSayEnvExpr.h

// ENV_CREATE - 脚本中创建子环境（智能宏）
// 用法1: ENV_CREATE("subEnvName", "description")           - 仅创建
// 用法2: LET(success, ENV_CREATE("subEnvName", "desc"))   - 获取创建结果
#define ENV_CREATE(name, desc) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvCreateExpr>( \
        NL::ExprWrapper(name).expr, \
        NL::ExprWrapper(desc).expr \
    ))

// ENV_DELETE - 脚本中删除子环境（智能宏）
// 用法1: ENV_DELETE("subEnvName")                - 仅删除
// 用法2: LET(success, ENV_DELETE("subEnvName"))  - 获取删除结果
#define ENV_DELETE(name) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvDeleteExpr>( \
        NL::ExprWrapper(name).expr \
    ))

// ENV_HAS - 脚本中检查子环境是否存在
// 用法: LET(exists, ENV_HAS("subEnvName"))
#define ENV_HAS(name) \
    NL::ExprWrapper(std::make_shared<NL::EnvHasExpr>( \
        NL::ExprWrapper(name).expr \
    ))

// ENV_LIST - 脚本中列出所有子环境
// 用法: LET(subs, ENV_LIST())
#define ENV_LIST() \
    NL::ExprWrapper(std::make_shared<NL::EnvListExpr>())

// ENV_GET - 脚本中获取子环境指针
// 用法: LET(subEnv, ENV_GET("subEnvName"))
#define ENV_GET(name) \
    NL::ExprWrapper(std::make_shared<NL::EnvGetExpr>( \
        NL::ExprWrapper(name).expr \
    ))

// ENV_SWITCH - 脚本中切换当前环境（智能宏）
// 用法1: ENV_SWITCH("subEnvName")                - 仅切换
// 用法2: LET(success, ENV_SWITCH("subEnvName"))  - 获取切换结果
#define ENV_SWITCH(name) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSwitchExpr>( \
        NL::ExprWrapper(name).expr \
    ))

// ==================== 环境属性和导航宏 ====================

// ENV_GET_NAME - 获取当前环境名称（智能宏）
// 用法: LET(envName, ENV_GET_NAME())
#define ENV_GET_NAME() \
    NL::SmartExprWrapper(std::make_shared<NL::EnvGetNameExpr>())

// ENV_SET_NAME - 设置当前环境名称（智能宏）
// 用法: ENV_SET_NAME("newName")
#define ENV_SET_NAME(name) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSetNameExpr>( \
        NL::ExprWrapper(name).expr \
    ))

// ENV_GET_DESC - 获取当前环境描述（智能宏）
// 用法: LET(envDesc, ENV_GET_DESC())
#define ENV_GET_DESC() \
    NL::SmartExprWrapper(std::make_shared<NL::EnvGetDescExpr>())

// ENV_SET_DESC - 设置当前环境描述（智能宏）
// 用法: ENV_SET_DESC("new description")
#define ENV_SET_DESC(desc) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSetDescExpr>( \
        NL::ExprWrapper(desc).expr \
    ))

// ENV_GET_PATH - 获取当前环境绝对路径（智能宏）
// 用法: LET(currentPath, ENV_GET_PATH())
#define ENV_GET_PATH() \
    NL::SmartExprWrapper(std::make_shared<NL::EnvGetPathExpr>())

// ENV_SWITCH_PARENT - 切换到父环境（智能宏）
// 用法1: ENV_SWITCH_PARENT()                      - 仅切换
// 用法2: LET(success, ENV_SWITCH_PARENT())        - 获取切换结果
#define ENV_SWITCH_PARENT() \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSwitchParentExpr>(":father"))

// ENV_SWITCH_PATH - 通过路径切换环境（支持绝对和相对路径）
// 用法1: ENV_SWITCH_PATH("/root/workspace")       - 绝对路径
// 用法2: ENV_SWITCH_PATH("../sibling")            - 相对路径（上一级的sibling）
// 用法3: ENV_SWITCH_PATH("./child")               - 相对路径（当前的child）
// 用法4: LET(success, ENV_SWITCH_PATH(path))      - 获取切换结果
#define ENV_SWITCH_PATH(path) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSwitchPathExpr>( \
        NL::ExprWrapper(path).expr \
    ))

// ENV_LIST_TREE - 列出当前环境下所有子环境的绝对路径（智能宏）
// 用法: LET(allPaths, ENV_LIST_TREE())
// 返回: 字符串数组，每个元素是一个绝对路径
#define ENV_LIST_TREE() \
    NL::SmartExprWrapper(std::make_shared<NL::EnvListTreeExpr>(":tree"))

// ENV_FIND - 模式查找环境（智能宏）
// 用法: LET(matches, ENV_FIND("pattern"))
// 返回: 字符串数组，包含所有路径中包含pattern的环境绝对路径
#define ENV_FIND(pattern) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvFindExpr>( \
        NL::ExprWrapper(pattern).expr \
    ))

// ==================== 环境变量宏 ====================

// ENV_ADD_INT - 脚本中添加int变量（智能宏）
// 用法1: ENV_ADD_INT("varName", 42, "description")           - 仅添加
// 用法2: LET(success, ENV_ADD_INT("varName", 42, "desc"))   - 获取添加结果
#define ENV_ADD_INT(name, value, desc) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvAddAttrExpr>( \
        "int", \
        NL::ExprWrapper(name).expr, \
        NL::ExprWrapper(value).expr, \
        NL::ExprWrapper(desc).expr \
    ))

// ENV_ADD_DOUBLE - 脚本中添加double变量（智能宏）
// 用法1: ENV_ADD_DOUBLE("varName", 3.14, "description")        - 仅添加
// 用法2: LET(success, ENV_ADD_DOUBLE("varName", 3.14, "desc")) - 获取添加结果
#define ENV_ADD_DOUBLE(name, value, desc) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvAddAttrExpr>( \
        "double", \
        NL::ExprWrapper(name).expr, \
        NL::ExprWrapper(value).expr, \
        NL::ExprWrapper(desc).expr \
    ))

// ENV_ADD_STR - 脚本中添加string变量（智能宏）
// 用法1: ENV_ADD_STR("varName", "value", "description")         - 仅添加
// 用法2: LET(success, ENV_ADD_STR("varName", "value", "desc"))  - 获取添加结果
#define ENV_ADD_STR(name, value, desc) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvAddAttrExpr>( \
        "str", \
        NL::ExprWrapper(name).expr, \
        NL::ExprWrapper(value).expr, \
        NL::ExprWrapper(desc).expr \
    ))

// ENV_HAS_ATTR - 脚本中检查变量是否存在
// 用法: LET(exists, ENV_HAS_ATTR("varName"))
#define ENV_HAS_ATTR(name) \
    NL::ExprWrapper(std::make_shared<NL::EnvHasAttrExpr>( \
        NL::ExprWrapper(name).expr \
    ))

// ENV_GET_INT - 脚本中获取int变量
// 用法: LET(value, ENV_GET_INT("varName"))
#define ENV_GET_INT(name) \
    NL::ExprWrapper(std::make_shared<NL::EnvGetAttrExpr>( \
        "int", \
        NL::ExprWrapper(name).expr \
    ))

// ENV_GET_DOUBLE - 脚本中获取double变量
// 用法: LET(value, ENV_GET_DOUBLE("varName"))
#define ENV_GET_DOUBLE(name) \
    NL::ExprWrapper(std::make_shared<NL::EnvGetAttrExpr>( \
        "double", \
        NL::ExprWrapper(name).expr \
    ))

// ENV_GET_STR - 脚本中获取string变量
// 用法: LET(value, ENV_GET_STR("varName"))
#define ENV_GET_STR(name) \
    NL::ExprWrapper(std::make_shared<NL::EnvGetAttrExpr>( \
        "str", \
        NL::ExprWrapper(name).expr \
    ))

// ENV_SET_INT - 脚本中设置int变量（智能宏）
// 用法1: ENV_SET_INT("varName", 100)               - 仅设置
// 用法2: LET(success, ENV_SET_INT("varName", 100)) - 获取设置结果
#define ENV_SET_INT(name, value) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSetAttrExpr>( \
        "int", \
        NL::ExprWrapper(name).expr, \
        NL::ExprWrapper(value).expr \
    ))

// ENV_SET_DOUBLE - 脚本中设置double变量（智能宏）
// 用法1: ENV_SET_DOUBLE("varName", 2.718)                - 仅设置
// 用法2: LET(success, ENV_SET_DOUBLE("varName", 2.718))  - 获取设置结果
#define ENV_SET_DOUBLE(name, value) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSetAttrExpr>( \
        "double", \
        NL::ExprWrapper(name).expr, \
        NL::ExprWrapper(value).expr \
    ))

// ENV_SET_STR - 脚本中设置string变量（智能宏）
// 用法1: ENV_SET_STR("varName", "newValue")                 - 仅设置
// 用法2: LET(success, ENV_SET_STR("varName", "newValue"))   - 获取设置结果
#define ENV_SET_STR(name, value) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSetAttrExpr>( \
        "str", \
        NL::ExprWrapper(name).expr, \
        NL::ExprWrapper(value).expr \
    ))

// ENV_DEL_ATTR - 脚本中删除变量（智能宏）
// 用法1: ENV_DEL_ATTR("varName")               - 仅删除
// 用法2: LET(success, ENV_DEL_ATTR("varName")) - 获取删除结果
#define ENV_DEL_ATTR(name) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvDelAttrExpr>( \
        NL::ExprWrapper(name).expr \
    ))

// ENV_LIST_ATTRS - 脚本中列出所有变量名
// 用法: LET(attrs, ENV_LIST_ATTRS())
#define ENV_LIST_ATTRS() \
    NL::ExprWrapper(std::make_shared<NL::EnvListAttrsExpr>())

// 类型无关的简洁环境读写；旧 ENV_*_INT/DOUBLE/STR 宏继续兼容。
#define ENV_READ(name) \
    NL::ExprWrapper(std::make_shared<NL::EnvGetAttrExpr>( \
        "", NL::ExprWrapper(name).expr \
    ))

#define ENV_WRITE(name, value) \
    NL::SmartExprWrapper(std::make_shared<NL::EnvSetAttrExpr>( \
        "", NL::ExprWrapper(name).expr, NL::ExprWrapper(value).expr \
    ))

// ================================================