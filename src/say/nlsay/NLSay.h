#pragma once

#include "Base/Inc/NLBaseInc.h"
#include "Base/Inc/NLAssert.h"
#include "Base/Data/UTF8/UTF8ToCode.h"
#include "Base/Data/String/StringCont.h"
#include "Base/Sys/MSConsole.h"
#include "NLSayValue.h"
#include "NLSayEnvironment.h"

#include "Depend/nlohmann/json.hpp"

#include <mutex>
#include <optional>


// 前向声明Environment类（全局命名空间）
class Environment;

namespace NL {

// ==================== 前向声明 ====================
class Context;
class Node;
class Expression;
class Statement;
class ScriptBuilder;

// 值类型位于 NLSayValue.h，解释器只依赖统一的 NL::Value 公共接口。

// ==================== 协程支持 ====================
struct AsyncTask {
    struct promise_type {
        Value current_value;
        std::exception_ptr exception;
        
        AsyncTask get_return_object() {
            return AsyncTask{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        
        std::suspend_always initial_suspend() { return {}; }
        std::suspend_always final_suspend() noexcept { return {}; }
        
        std::suspend_always yield_value(Value value) {
            current_value = value;
            return {};
        }
        
        void return_value(Value value) {
            current_value = value;
        }
        
        void unhandled_exception() {
            exception = std::current_exception();
        }
    };
    
    std::coroutine_handle<promise_type> handle;
    
    AsyncTask(std::coroutine_handle<promise_type> h) : handle(h) {}
    
    ~AsyncTask() {
        if (handle) handle.destroy();
    }
    
    AsyncTask(AsyncTask&& other) noexcept : handle(other.handle) {
        other.handle = nullptr;
    }
    
    AsyncTask& operator=(AsyncTask&& other) noexcept {
        if (this != &other) {
            if (handle) handle.destroy();
            handle = other.handle;
            other.handle = nullptr;
        }
        return *this;
    }
    
    AsyncTask(const AsyncTask&) = delete;
    AsyncTask& operator=(const AsyncTask&) = delete;
    
    bool resume() {
        if (!handle || handle.done()) return false;
        handle.resume();
        return !handle.done();
    }
    
    bool done() const {
        return !handle || handle.done();
    }
    
    Value current_value() const {
        if (!handle) return Value();
        if (handle.promise().exception) std::rethrow_exception(handle.promise().exception);
        return handle.promise().current_value;
    }
};

// ==================== 运行时状态 ====================
class RuntimeInspector;

struct StackInsideScopeValue {
    
    // BlockStmt
    size_t lastExecutedIndex = 0;
    size_t insideIndex = 0; // 内部执行位置

    // 保存参数
    std::vector<Value> argValues;

    // 条件是否已处理 - 用于IfStmt 和 WhileStmt等
    bool conditionProcessed = false;
    Value conditionValue;

    // for in 执行状态追踪（支持异步挂起恢复）
    bool hasEvaluatedIterable = false;
    Value cachedIterable;
    size_t currentIndex = 0;
    std::vector<std::string> cachedKeys;  // 用于 map 遍历

    // for / switch 执行状态追踪（支持多实例重入与异步挂起恢复）
    bool forInitialized = false;
    bool forResumingBody = false;

    bool switchEvaluated = false;
    Value switchValue;
    size_t switchMatchedCase = SIZE_MAX;
    bool switchMatchedDefault = false;
    size_t switchCaseIndex = 0;

    // 每次脚本函数调用的独立返回槽，避免无 return 函数继承上一次结果。
    bool functionCallInitialized = false;
    bool savedHasReturned = false;
    Value savedReturnValue;
};

// 异步调用表达式（问题2）
using AsyncCallback = std::function<AsyncTask(RuntimeInspector&, const std::vector<Value>&)>;
using HostCallback = std::function<Value(RuntimeInspector&, const std::vector<Value>&)>;

// 函数类型枚举
enum class BoundFunctionType {
    SCRIPT_FUNCTION,    // 脚本函数 (FUNC定义)
    ASYNC_STATIC,       // 静态异步函数 (ASYNC)
    ASYNC_MEMBER        // 成员异步函数 (ASYNC_MEM)
};

// 绑定函数信息
struct BoundFunction {
    BoundFunctionType type;
    
    // 用于脚本函数
    std::shared_ptr<class FunctionNode> scriptFunc;
    
    // 用于异步函数
    AsyncCallback asyncCallback;
    
    BoundFunction() : type(BoundFunctionType::SCRIPT_FUNCTION) {}
    
    // 脚本函数构造
    BoundFunction(std::shared_ptr<class FunctionNode> func) 
        : type(BoundFunctionType::SCRIPT_FUNCTION), scriptFunc(func) {}
    
    // 静态异步函数构造
    BoundFunction(AsyncCallback callback) 
        : type(BoundFunctionType::ASYNC_STATIC), asyncCallback(callback) {}
    
    // 成员异步函数构造（通过lambda包装）
    template<typename ClassType>
    BoundFunction(ClassType* obj, AsyncTask (ClassType::*memberFunc)(RuntimeInspector&, const std::vector<Value>&)) 
        : type(BoundFunctionType::ASYNC_MEMBER) {
        asyncCallback = [obj, memberFunc](RuntimeInspector& inspector, const std::vector<Value>& args) -> AsyncTask {
            return (obj->*memberFunc)(inspector, args);
        };
    }
};

// 全局函数注册表
class FunctionRegistry {
private:
    mutable std::mutex mutex;
    dic<str, BoundFunction> registry;

public:
    static FunctionRegistry& instance() {
        static FunctionRegistry inst;
        return inst;
    }

    void registerScriptFunction(const std::string& name, std::shared_ptr<FunctionNode> func) {
        std::lock_guard lock(mutex);
        registry[name] = BoundFunction(std::move(func));
    }

    void registerAsyncFunction(const std::string& name, AsyncCallback callback) {
        std::lock_guard lock(mutex);
        registry[name] = BoundFunction(std::move(callback));
    }

    template<typename ClassType>
    void registerAsyncMember(const std::string& name, ClassType* obj,
                            AsyncTask (ClassType::*memberFunc)(RuntimeInspector&, const std::vector<Value>&)) {
        std::lock_guard lock(mutex);
        registry[name] = BoundFunction(obj, memberFunc);
    }

    bool hasFunction(const std::string& name) const {
        std::lock_guard lock(mutex);
        return registry.find(name) != registry.end();
    }

    // 返回快照，避免查找后参数求值或另一线程修改注册表导致悬空。
    std::optional<BoundFunction> getFunction(const std::string& name) const {
        std::lock_guard lock(mutex);
        auto it = registry.find(name);
        if (it == registry.end()) return std::nullopt;
        return it->second;
    }

    void removeFunction(const std::string& name) {
        std::lock_guard lock(mutex);
        registry.erase(name);
    }

    void clear() {
        std::lock_guard lock(mutex);
        registry.clear();
    }

    std::vector<std::string> listFunctions() const {
        std::lock_guard lock(mutex);
        std::vector<std::string> names;
        names.reserve(registry.size());
        for (const auto& pair : registry) names.push_back(pair.first);
        return names;
    }
};

class Context {
public:
    arr<std::map<std::string, Value>> scopes;
    arr<std::shared_ptr<StackInsideScopeValue>> stackInsideScopes;
    dic<str, std::shared_ptr<class FunctionNode>> functions;
    dic<str, BoundFunction> bindings; // 当前脚本实例的宿主函数，不污染全局注册表
    
    int iStackInsideIndex = 0;

    Value returnValue;
    Value yieldValue;  // 新增：用于存储yield的值
    bool hasReturned = false;
    bool breakFlag = false;
    bool continueFlag = false;
    
    std::shared_ptr<Node> suspendedNode;
    std::shared_ptr<AsyncTask> currentAsyncTask;
    std::shared_ptr<AsyncCallback> currentAsyncCallback; // 挂起期间保活协程闭包
    
    // 沙箱执行配额与全局表隔离 (默认全部放开, 100% 兼容既有 NLSay 行为)
    uint64_t maxAstSteps = 0;        // 0 = 不限制; >0 时每条语句与循环迭代计步, 超限立即安全中断
    uint64_t astStepsUsed = 0;
    int maxCallDepth = 0;            // 0 = 不限制; >0 时限制脚本函数嵌套调用深度
    int currentCallDepth = 0;
    bool allowGlobalRegistry = true; // false = 严格实例隔离, 禁止回退到进程全局 FunctionRegistry
    bool quietSandboxErrors = false; // true = 异常直接抛出给宿主, 不刷控制台
    size_t maxStringBytes = 0;       // 0 = 不限制; >0 时限制单个字符串最大字节数
    size_t maxContainerElements = 0; // 0 = 不限制; >0 时限制数组/映射最大元素数
    // Optional host hook called with the source line of each statement as it
    // starts executing (used by the console/blueprint live flow highlight).
    std::function<void(int)> statementObserver;

    // Live execution trace: active script-function call stack and current
    // statement line (consumed by the blueprint stack/variables inspector).
    struct CallFrame {
        std::string name;
        int call_line = 0; // line in the caller that invoked this function
        int def_line = 0;  // line where this function was defined
    };
    std::vector<CallFrame> callStack;
    int currentStatementLine = 0;
    struct CallFrameGuard {
        Context & ctx;
        CallFrameGuard(Context & c, std::string name, int callLine, int defLine)
            : ctx(c) {
            ctx.callStack.push_back(
                CallFrame{std::move(name), callLine, defLine});
        }
        ~CallFrameGuard() {
            if (!ctx.callStack.empty()) ctx.callStack.pop_back();
        }
    };

    void resetStepBudget() {
        this->astStepsUsed = 0;
        this->currentCallDepth = 0;
    }

    void checkValueQuota(const Value& v) const {
        if (this->maxStringBytes > 0 && v.type == Value::Type::STRING) {
            if (v.asString().size() > this->maxStringBytes) {
                throw std::runtime_error("Script string size quota exceeded");
            }
        }
        if (this->maxContainerElements > 0 &&
            (v.type == Value::Type::ARRAY || v.type == Value::Type::MAP)) {
            if (v.size() > this->maxContainerElements) {
                throw std::runtime_error("Script container quota exceeded");
            }
        }
    }

    void consumeStep() {
        if (this->maxAstSteps > 0) {
            if (++this->astStepsUsed > this->maxAstSteps) {
                throw std::runtime_error("Script step budget exceeded");
            }
        }
    }

    struct CallDepthGuard {
        Context& ctx;
        bool active = false;
        explicit CallDepthGuard(Context& c) : ctx(c) {
            if (ctx.maxCallDepth > 0 && ctx.currentCallDepth >= ctx.maxCallDepth) {
                throw std::runtime_error("Script call depth exceeded");
            }
            ++ctx.currentCallDepth;
            active = true;
        }
        ~CallDepthGuard() {
            if (active && ctx.currentCallDepth > 0) --ctx.currentCallDepth;
        }
    };

    // 运行时检查器 - 改为智能指针，持久化保存
    std::shared_ptr<RuntimeInspector> inspector;
    
    Context(IEnvironment* env = nullptr) {
        pushScope(); // 全局作用域
        // 创建持久化的inspector（不关联环境）
        inspector = std::make_shared<RuntimeInspector>(this, nullptr, env);
    }

    // 当前是否挂起 -- 只在语句运行后有效. 
    bool isSuspended() {
        return this->suspended;
    }

    // 设置挂起
    void setSuspended(bool suspended, bool setFinished = true) {
        this->iStackInsideIndex = 0;
        this->suspended = suspended;
        if (setFinished && !suspended) {
            this->bFinished = true;
        }
    }

    // 结束一次调用
    void FinishOneCall() {
        this->iStackInsideIndex = 0;
        if (!this->isSuspended()) {
            this->bFinished = true;
        } else {
            this->bFinished = false;
        }        
    }

    // 是否全部执行完毕
    bool isFinished() {
        return this->bFinished;
    }

    void pushScope() {
        if (this->isFinished()) {
            scopes.push_back({});
            stackInsideScopes.push_back(std::make_shared<StackInsideScopeValue>());
        } else {
            this->iStackInsideIndex++;
            if (this->iStackInsideIndex == stackInsideScopes.size()) {
                this->bFinished = true;
                scopes.push_back({});
                stackInsideScopes.push_back(std::make_shared<StackInsideScopeValue>());
            }            
        }
    }

    // 获取当前层的变量
    std::shared_ptr<StackInsideScopeValue> getInsideScops() {
        pub_assert(stackInsideScopes.size() > 0 && this->iStackInsideIndex < stackInsideScopes.size());
        if (!this->isFinished()) {
            return stackInsideScopes[this->iStackInsideIndex];
        }
        return stackInsideScopes.back();
    }
    
    void popScope() {
        if (scopes.size() > 1) { // 保留全局作用域
            scopes.pop_back();
            stackInsideScopes.pop_back();
            if (this->iStackInsideIndex > 0) {
                this->iStackInsideIndex--;
            }
        }
    }
    
    void setVariable(const std::string& name, const Value& value) {
        pub_assert(scopes.size() > 0);
        scopes.back()[name] = value;
    }
    
    void updateVariable(const std::string& name, const Value& value) {
        // 从当前作用域向上查找并更新
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
            if (it->find(name) != it->end()) {
                (*it)[name] = value;
                return;
            }
        }
        // 如果找不到，在当前作用域创建
        setVariable(name, value);
    }
    
    Value getVariable(const std::string& name) {
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
            if (it->find(name) != it->end()) {
                return (*it)[name];
            }
        }
        throw std::runtime_error("Variable not found: " + name);
    }
    
    Value& mutableVariable(const std::string& name) {
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) return found->second;
        }
        throw std::runtime_error("Variable not found: " + name);
    }

    bool hasVariable(const std::string& name) {
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
            if (it->find(name) != it->end()) {
                return true;
            }
        }
        return false;
    }
    
    void defineFunction(const std::string& name, std::shared_ptr<class FunctionNode> func) {
        functions[name] = std::move(func);
    }

    void bindAsync(const std::string& name, AsyncCallback callback) {
        bindings[name] = BoundFunction(std::move(callback));
    }

    void bindHost(const std::string& name, HostCallback callback) {
        bindings[name] = BoundFunction(AsyncCallback(
            [callback = std::move(callback)](RuntimeInspector& inspector, const std::vector<Value>& args) -> AsyncTask {
                co_return callback(inspector, args);
            }));
    }

    std::shared_ptr<class FunctionNode> getFunction(const std::string& name) {
        auto it = functions.find(name);
        if (it != functions.end()) return it->second;

        if (allowGlobalRegistry) {
            auto boundFunc = FunctionRegistry::instance().getFunction(name);
            if (boundFunc && boundFunc->type == BoundFunctionType::SCRIPT_FUNCTION) return boundFunc->scriptFunc;
        }
        throw std::runtime_error("Function not found: " + name);
    }

    bool hasFunction(const std::string& name) {
        if (functions.find(name) != functions.end() || bindings.find(name) != bindings.end()) return true;
        return allowGlobalRegistry && FunctionRegistry::instance().hasFunction(name);
    }

    std::optional<BoundFunction> getBoundFunction(const std::string& name) {
        auto local = functions.find(name);
        if (local != functions.end()) return BoundFunction(local->second);
        auto binding = bindings.find(name);
        if (binding != bindings.end()) return binding->second;
        if (!allowGlobalRegistry) return std::nullopt;
        return FunctionRegistry::instance().getFunction(name);
    }    
    
    // 调试接口
    void printScopes() const {
        std::cout << "=== Scopes Debug ===" << std::endl;
        for (size_t i = 0; i < scopes.size(); ++i) {
            std::cout << "Scope " << i << ":" << std::endl;
            for (const auto& pair : scopes[i]) {
                std::cout << "  " << pair.first << " = " << pair.second.asString() << std::endl;
            }
        }
        std::cout << "===================" << std::endl;
    }

private:    
    // 执行状态管理
    bool suspended = false;
    bool bFinished = true;
};

// ==================== AST节点 ====================
class Node {
public:
    int sourceLine = 0; // 1-based line in the source script (0 = unknown)
    virtual ~Node() = default;
    virtual Value eval(Context& ctx) = 0;
};

class Expression : public Node {};
class Statement : public Node {};

// 字面量表达式
class LiteralExpr : public Expression {
public:
    Value value;
    LiteralExpr(const Value& v) : value(v) {}
    Value eval(Context& ctx) override { return value; }
};

// 变量表达式
class VarExpr : public Expression {
public:
    std::string name;
    VarExpr(const std::string& n) : name(n) {}
    Value eval(Context& ctx) override { return ctx.getVariable(name); }
};

// 数组/Map访问表达式
class ArrayAccessExpr : public Expression {
public:
    std::shared_ptr<Expression> array;
    std::shared_ptr<Expression> index;
    
    ArrayAccessExpr(std::shared_ptr<Expression> arr, std::shared_ptr<Expression> idx)
        : array(arr), index(idx) {}
    
    Value eval(Context& ctx) override {
        Value container = array->eval(ctx);
        Value idx = index->eval(ctx);
        
        if (container.type == Value::Type::ARRAY) {
            return container.at(idx.asInt());
        } else if (container.type == Value::Type::MAP) {
            // Map 使用字符串键
            std::string key = idx.asString();
            return container.get(key);
        }
        
        throw std::runtime_error("Cannot index non-array/map type");
    }
};

// 映射访问表达式
class MapAccessExpr : public Expression {
public:
    std::shared_ptr<Expression> map;
    std::string key;
    
    MapAccessExpr(std::shared_ptr<Expression> m, const std::string& k)
        : map(m), key(k) {}
    
    Value eval(Context& ctx) override {
        Value m = map->eval(ctx);
        if (const Value* found = m.find(key)) return *found;
        return Value();
    }
};

// 一元运算表达式
class UnaryExpr : public Expression {
public:
    std::shared_ptr<Expression> operand;
    std::string op;
    
    UnaryExpr(const std::string& o, std::shared_ptr<Expression> operand)
        : op(o), operand(operand) {}
    
    Value eval(Context& ctx) override {
        Value v = operand->eval(ctx);
        
        if (op == "!") return !v;
        if (op == "-") return -v;
        if (op == "+") return v;
        
        return Value(0);
    }
};

// 二元运算表达式
class BinaryExpr : public Expression {
public:
    std::shared_ptr<Expression> left;
    std::shared_ptr<Expression> right;
    std::string op;
    
    BinaryExpr(std::shared_ptr<Expression> l, const std::string& o, std::shared_ptr<Expression> r)
        : left(l), op(o), right(r) {}
    
    Value eval(Context& ctx) override {
        Value lv = left->eval(ctx);
        // 逻辑运算必须短路，避免无意义的右侧求值和副作用。
        if (op == "&&" && !lv.truthy()) return Value(false);
        if (op == "||" && lv.truthy()) return Value(true);
        Value rv = right->eval(ctx);
        
        if (op == "+") {
            Value res = lv + rv;
            ctx.checkValueQuota(res);
            return res;
        }
        if (op == "-") return lv - rv;
        if (op == "*") return lv * rv;
        if (op == "/") return lv / rv;
        if (op == "%") return lv % rv;
        if (op == ">") return lv > rv;
        if (op == "<") return lv < rv;
        if (op == ">=") return lv >= rv;
        if (op == "<=") return lv <= rv;
        if (op == "==") return Value(lv == rv ? 1 : 0);
        if (op == "!=") return Value(lv != rv ? 1 : 0);
        if (op == "&&") return Value(lv.truthy() && rv.truthy());
        if (op == "||") return Value(lv.truthy() || rv.truthy());
        
        return Value(0);
    }
};

// 函数调用表达式
class CallExpr : public Expression {
public:
    std::string funcName;
    std::vector<std::shared_ptr<Expression>> args;
    
    CallExpr(const std::string& name) : funcName(name) {}
    
    void addArg(std::shared_ptr<Expression> arg) {
        args.push_back(arg);
    }
    
    Value eval(Context& ctx) override;

private:
    // 异步函数调用逻辑（从 AsyncCallExpr 提取）
    Value callAsyncFunction(Context& ctx, AsyncCallback callback, const std::vector<Value>& argValues);
};

class AsyncCallExpr : public Expression {
public:
    AsyncCallback callback;
    std::vector<std::shared_ptr<Expression>> args;
    
    // 构造函数：支持静态函数/全局函数
    AsyncCallExpr(AsyncCallback cb) : callback(cb) {}
    
    // 构造函数：支持成员函数
    template<typename ClassType>
    AsyncCallExpr(ClassType* obj, AsyncTask (ClassType::*memberFunc)(RuntimeInspector&, const std::vector<Value>&)) {
        // 使用lambda包装成员函数调用
        callback = [obj, memberFunc](RuntimeInspector& inspector, const std::vector<Value>& args) -> AsyncTask {
            return (obj->*memberFunc)(inspector, args);
        };
    }
    
    void addArg(std::shared_ptr<Expression> arg) {
        args.push_back(arg);
    }
    
    Value eval(Context& ctx) override {
        // 如果已经有挂起的任务，继续执行
        if (!ctx.isFinished() && ctx.currentAsyncTask && ctx.suspendedNode.get() == this) {
            bool stillRunning = ctx.currentAsyncTask->resume();
            
            if (stillRunning) {
                // 仍在运行，返回当前值并保持挂起状态
                ctx.setSuspended(true);
                return ctx.currentAsyncTask->current_value();
            } else {
                // 执行完成，清除挂起状态
                Value result = ctx.currentAsyncTask->current_value();
                ctx.setSuspended(false);
                ctx.suspendedNode = nullptr;
                ctx.currentAsyncTask = nullptr;
                return result;
            }
        }
        
        ctx.pushScope();

        auto is = ctx.getInsideScops();

        Value lastValue;
        for (is->insideIndex = is->lastExecutedIndex; is->insideIndex < args.size(); ++is->insideIndex) {
            lastValue = args[is->insideIndex]->eval(ctx);

            // 检查是否被挂起
            if (ctx.isSuspended()) {
                is->lastExecutedIndex = is->insideIndex;
                return lastValue;
            }

            is->lastExecutedIndex = is->insideIndex + 1;
            is->argValues.push_back(lastValue);
        }

        // 使用Context中持久化的inspector
        if (!ctx.inspector) {
            ctx.inspector = std::make_shared<RuntimeInspector>(&ctx, nullptr, nullptr);
        }
        
        // 传递引用，但inspector对象本身在Context中持久化
        auto task = std::make_shared<AsyncTask>(callback(*ctx.inspector, is->argValues));        
        
        // 启动协程
        bool stillRunning = task->resume();
        
        if (stillRunning) {
            // 需要挂起
            ctx.setSuspended(true);
            ctx.suspendedNode = std::shared_ptr<Node>(this, [](Node*){});
            ctx.currentAsyncTask = task;
            return task->current_value();
        }

        // 任务已完成
        is->lastExecutedIndex = 0;
        ctx.popScope();
        ctx.setSuspended(false);
        return task->current_value();
    }
};

// 数组字面量表达式
class ArrayLiteralExpr : public Expression {
public:
    std::vector<std::shared_ptr<Expression>> elements;
    
    void addElement(std::shared_ptr<Expression> elem) {
        elements.push_back(elem);
    }
    
    Value eval(Context& ctx) override {
        if (ctx.maxContainerElements > 0 && elements.size() > ctx.maxContainerElements) {
            throw std::runtime_error("Script container quota exceeded");
        }
        std::vector<Value> arr;
        for (auto& elem : elements) {
            arr.push_back(elem->eval(ctx));
        }
        Value res(std::move(arr));
        ctx.checkValueQuota(res);
        return res;
    }
};

// Map字面量表达式
class MapLiteralExpr : public Expression {
public:
    std::vector<std::pair<std::shared_ptr<Expression>, std::shared_ptr<Expression>>> entries;
    
    void addEntry(std::shared_ptr<Expression> key, std::shared_ptr<Expression> value) {
        entries.push_back({key, value});
    }
    
    Value eval(Context& ctx) override {
        if (ctx.maxContainerElements > 0 && entries.size() > ctx.maxContainerElements) {
            throw std::runtime_error("Script container quota exceeded");
        }
        std::map<std::string, Value> map;
        for (auto& entry : entries) {
            Value keyVal = entry.first->eval(ctx);
            Value valueVal = entry.second->eval(ctx);
            
            // 键可以是字符串或数字，统一转换为字符串作为map的key
            std::string key = keyVal.asString();
            map[key] = valueVal;
        }
        Value res(std::move(map));
        ctx.checkValueQuota(res);
        return res;
    }
};

// 块语句
class BlockStmt : public Statement {
public:
    std::vector<std::shared_ptr<Node>> statements;
    bool createScope = true;

    void addStatement(std::shared_ptr<Node> stmt) {
        statements.push_back(stmt);
    }
    
    Value eval(Context& ctx) override {
        if (createScope) {
            ctx.pushScope();
        }

        auto is = ctx.getInsideScops();

        Value lastValue;
        
        // 从上次执行的位置继续
        for (is->insideIndex = is->lastExecutedIndex; is->insideIndex < statements.size(); ++is->insideIndex) {
            if (ctx.hasReturned || ctx.breakFlag || ctx.continueFlag) break;
            ctx.consumeStep();
            const int stmtLine = statements[is->insideIndex]->sourceLine;
            if (stmtLine > 0) {
                ctx.currentStatementLine = stmtLine;
                if (ctx.statementObserver) ctx.statementObserver(stmtLine);
            }
            
            lastValue = statements[is->insideIndex]->eval(ctx);
            
            // 检查是否被挂起
            if (ctx.isSuspended()) {
                is->lastExecutedIndex = is->insideIndex;
                return lastValue;
            }
            
            is->lastExecutedIndex = is->insideIndex + 1;
        }
        
        // 全部执行完成，重置状态
        is->lastExecutedIndex = 0;
        
        if (createScope) {
            ctx.popScope();
        }
        
        return lastValue;
    }
};

// 赋值语句（问题1：使用updateVariable）
class LetStmt : public Statement {
public:
    std::string varName;
    std::shared_ptr<Expression> expr;
    
    LetStmt(const std::string& name, std::shared_ptr<Expression> e)
        : varName(name), expr(e) {}
    
    Value eval(Context& ctx) override {
        Value v = expr->eval(ctx);
        if (ctx.isSuspended()) {
            return v;
        }
        // 使用updateVariable代替setVariable
        ctx.updateVariable(varName, v);
        return v;
    }
};

// IF语句
class IfStmt : public Statement {
public:
    std::shared_ptr<Expression> condition;
    std::shared_ptr<BlockStmt> thenBlock;
    std::shared_ptr<BlockStmt> elseBlock;
    
    IfStmt(std::shared_ptr<Expression> cond) : condition(cond) {
        thenBlock = std::make_shared<BlockStmt>();
        thenBlock->createScope = true; // IF块创建独立作用域
        elseBlock = nullptr;
    }
    
    Value eval(Context& ctx) override {
        ctx.pushScope();

        auto is = ctx.getInsideScops();

        Value cond;
        if (is->conditionProcessed) {
            cond = is->conditionValue;
        } else {
            cond = condition->eval(ctx);
        }
        
        if (ctx.isSuspended()) {
            return cond;
        }

        is->conditionProcessed = true;
        is->conditionValue = cond;

        Value ret;

        if (cond.truthy()) {
            ret = thenBlock->eval(ctx);
        } else if (elseBlock) {
            ret = elseBlock->eval(ctx);
        }

        if (ctx.isSuspended()) {
            return ret;
        }

        ctx.popScope();

        return Value(0);
    }
};

// SWITCH语句（状态保存在 Context 栈帧，支持无状态 AST 并发与异步恢复）
class SwitchStmt : public Statement {
public:
    std::shared_ptr<Expression> switchExpr;
    std::vector<std::pair<std::shared_ptr<Expression>, std::shared_ptr<BlockStmt>>> cases;
    std::shared_ptr<BlockStmt> defaultBlock;
    
    SwitchStmt(std::shared_ptr<Expression> expr) 
        : switchExpr(expr), defaultBlock(nullptr) {}
    
    void addCase(std::shared_ptr<Expression> caseExpr, std::shared_ptr<BlockStmt> block) {
        cases.push_back({caseExpr, block});
    }
    
    void setDefault(std::shared_ptr<BlockStmt> block) {
        defaultBlock = block;
    }
    
    Value eval(Context& ctx) override {
        ctx.pushScope();
        auto is = ctx.getInsideScops();

        auto finishSwitch = [&]() {
            is->switchEvaluated = false;
            is->switchValue = Value();
            is->switchMatchedCase = SIZE_MAX;
            is->switchMatchedDefault = false;
            is->switchCaseIndex = 0;
            ctx.popScope();
        };

        if (is->switchEvaluated) {
            if (is->switchMatchedCase != SIZE_MAX && is->switchMatchedCase < cases.size()) {
                Value result = cases[is->switchMatchedCase].second->eval(ctx);
                if (ctx.isSuspended()) return result;
                if (ctx.breakFlag) ctx.breakFlag = false;
                finishSwitch();
                return result;
            }
            if (is->switchMatchedDefault && defaultBlock) {
                Value result = defaultBlock->eval(ctx);
                if (ctx.isSuspended()) return result;
                if (ctx.breakFlag) ctx.breakFlag = false;
                finishSwitch();
                return result;
            }
        } else {
            is->switchValue = switchExpr->eval(ctx);
            if (ctx.isSuspended()) return is->switchValue;
            is->switchEvaluated = true;
            is->switchCaseIndex = 0;
        }
        
        for (; is->switchCaseIndex < cases.size(); ++is->switchCaseIndex) {
            Value caseValue = cases[is->switchCaseIndex].first->eval(ctx);
            if (ctx.isSuspended()) return caseValue;
            
            if (is->switchValue == caseValue) {
                is->switchMatchedCase = is->switchCaseIndex;
                Value result = cases[is->switchCaseIndex].second->eval(ctx);
                if (ctx.isSuspended()) return result;
                if (ctx.breakFlag) ctx.breakFlag = false;
                finishSwitch();
                return result;
            }
        }
        
        if (defaultBlock) {
            is->switchMatchedDefault = true;
            Value result = defaultBlock->eval(ctx);
            if (ctx.isSuspended()) return result;
            if (ctx.breakFlag) ctx.breakFlag = false;
            finishSwitch();
            return result;
        }
        
        finishSwitch();
        return Value(0);
    }
};

// WHILE语句
class WhileStmt : public Statement {
public:
    std::shared_ptr<Expression> condition;
    std::shared_ptr<BlockStmt> body;
    
    WhileStmt(std::shared_ptr<Expression> cond) : condition(cond) {
        body = std::make_shared<BlockStmt>();
        body->createScope = true; // WHILE块创建独立作用域
    }
    
    Value eval(Context& ctx) override {
        Value lastValue;
        // 从异步挂起态恢复时直接重入循环体, 避免重算 condition 内的函数调用冲毁挂起栈帧
        if (!ctx.isFinished()) {
            lastValue = body->eval(ctx);
            if (ctx.isSuspended()) {
                return lastValue;
            }
            if (ctx.breakFlag) {
                ctx.breakFlag = false;
                return lastValue;
            }
            if (ctx.continueFlag) {
                ctx.continueFlag = false;
            }
        }
        while (condition->eval(ctx).truthy() && !ctx.hasReturned) {
            ctx.consumeStep();
            ctx.breakFlag = false;
            ctx.continueFlag = false;
            
            lastValue = body->eval(ctx);
            
            // 检查是否被异步挂起
            if (ctx.isSuspended()) {
                return lastValue;
            }
            
            if (ctx.breakFlag) {
                ctx.breakFlag = false;
                break;
            }
            if (ctx.continueFlag) {
                ctx.continueFlag = false;
                continue;
            }
        }
        return lastValue;
    }
};

// FOR语句（C风格，执行帧保存在 Context 栈以安全支持异步挂起恢复）
class ForStmt : public Statement {
public:
    std::shared_ptr<Statement> init;
    std::shared_ptr<Expression> condition;
    std::shared_ptr<Statement> increment;
    std::shared_ptr<BlockStmt> body;
    
    ForStmt(std::shared_ptr<Statement> i, std::shared_ptr<Expression> c, std::shared_ptr<Statement> inc)
        : init(i), condition(c), increment(inc) {
        body = std::make_shared<BlockStmt>();
        body->createScope = false; // 不创建额外作用域，因为FOR本身会创建
    }
    
    Value eval(Context& ctx) override {
        ctx.pushScope(); // FOR创建独立作用域（恢复时复用同一层帧）
        auto is = ctx.getInsideScops();

        if (!is->forInitialized) {
            if (init) {
                init->eval(ctx);
                if (ctx.isSuspended()) {
                    return Value(0);
                }
            }
            is->forInitialized = true;
        }
        
        Value lastValue;
        if (is->forResumingBody) {
            lastValue = body->eval(ctx);
            if (ctx.isSuspended()) {
                return lastValue;
            }
            is->forResumingBody = false;

            if (ctx.breakFlag) {
                ctx.breakFlag = false;
                is->forInitialized = false;
                ctx.popScope();
                return lastValue;
            }
            if (ctx.continueFlag) {
                ctx.continueFlag = false;
            }
            if (ctx.hasReturned) {
                is->forInitialized = false;
                ctx.popScope();
                return lastValue;
            }
            if (increment) {
                increment->eval(ctx);
                if (ctx.isSuspended()) return lastValue;
            }
        }

        while (!ctx.hasReturned) {
            if (condition) {
                const bool condOk = condition->eval(ctx).truthy();
                if (ctx.isSuspended()) return lastValue;
                if (!condOk) break;
            }
            ctx.consumeStep();
            ctx.breakFlag = false;
            ctx.continueFlag = false;
            
            is->forResumingBody = true;
            lastValue = body->eval(ctx);
            
            if (ctx.isSuspended()) {
                return lastValue;
            }
            is->forResumingBody = false;
            
            if (ctx.breakFlag) {
                ctx.breakFlag = false;
                break;
            }
            if (ctx.continueFlag) {
                ctx.continueFlag = false;
            }
            if (ctx.hasReturned) break;
            
            if (increment) {
                increment->eval(ctx);
                if (ctx.isSuspended()) return lastValue;
            }
        }
        
        is->forInitialized = false;
        is->forResumingBody = false;
        ctx.popScope();
        return lastValue;
    }
};

// FOR-IN语句（范围循环）
class ForInStmt : public Statement {
public:
    std::string varName;
    std::shared_ptr<Expression> iterable;
    std::shared_ptr<BlockStmt> body;
    
    // //~ 执行状态追踪（支持异步挂起恢复）
    // bool hasEvaluatedIterable = false;
    // Value cachedIterable;
    // size_t currentIndex = 0;
    // std::vector<std::string> cachedKeys;  // 用于 map 遍历
    
    ForInStmt(const std::string& var, std::shared_ptr<Expression> iter)
        : varName(var), iterable(iter) {
        body = std::make_shared<BlockStmt>();
        body->createScope = false;
    }
    
    Value eval(Context& ctx) override {
       
        ctx.pushScope(); // FORIN创建独立作用域

        auto is = ctx.getInsideScops();
        
        // 评估可迭代对象（只在首次执行）
        if (!is->hasEvaluatedIterable) {
            is->cachedIterable = iterable->eval(ctx);
            is->hasEvaluatedIterable = true;
            
            if (ctx.isSuspended()) {
                return is->cachedIterable;
            }
            
            // 如果是 map，提取所有键
            if (is->cachedIterable.type == Value::Type::MAP) {
                for (const auto& pair : is->cachedIterable.map()) {
                    is->cachedKeys.push_back(pair.first);
                }
            }
        }
        
        Value lastValue;

        if (is->cachedIterable.type == Value::Type::ARRAY) {
            // 从当前索引继续执行（支持异步挂起恢复）
            while (is->currentIndex < is->cachedIterable.array().size()) {
                ctx.consumeStep();
                ctx.setVariable(varName, is->cachedIterable.array()[is->currentIndex]);

                ctx.breakFlag = false;
                ctx.continueFlag = false;
                
                lastValue = body->eval(ctx);
                
                if (ctx.isSuspended()) {
                    // 挂起时不增加索引，下次从同一位置继续
                    return lastValue;
                }
                
                if (ctx.breakFlag) {
                    ctx.breakFlag = false;
                    break;
                }
                if (ctx.continueFlag) {
                    ctx.continueFlag = false;
                }
                if (ctx.hasReturned) break;
                
                // 本次迭代完成，移动到下一个
                is->currentIndex++;
            }
        } else if (is->cachedIterable.type == Value::Type::MAP) {
            // 遍历 map，返回键
            while (is->currentIndex < is->cachedKeys.size()) {
                ctx.consumeStep();
                ctx.setVariable(varName, Value(is->cachedKeys[is->currentIndex]));
                
                ctx.breakFlag = false;
                ctx.continueFlag = false;
                
                lastValue = body->eval(ctx);
                
                if (ctx.isSuspended()) {
                    // 挂起时不增加索引，下次从同一位置继续
                    return lastValue;
                }
                
                if (ctx.breakFlag) {
                    ctx.breakFlag = false;
                    break;
                }
                if (ctx.continueFlag) {
                    ctx.continueFlag = false;
                }
                if (ctx.hasReturned) break;
                
                // 本次迭代完成，移动到下一个
                is->currentIndex++;
            }
        }
        
        ctx.popScope();
        
        return lastValue;
    }
};

// 函数定义
class FunctionNode : public Statement {
public:
    std::string name;
    std::vector<std::string> params;
    std::shared_ptr<BlockStmt> body;
    bool isGlobalMode = false; // 新增：是否以全局模式运行
    
    FunctionNode(const std::string& n) : name(n) {
        body = std::make_shared<BlockStmt>();
        body->createScope = false; // 函数自己会创建作用域
    }
    
    void addParam(const std::string& param) {
        params.push_back(param);
    }
    
    Value eval(Context& ctx) override {
        ctx.defineFunction(name, std::shared_ptr<FunctionNode>(this, [](FunctionNode*){}));
        return Value(0);
    }

    // 外部执行
    Value step(Context& ctx, const std::vector<Value>& args = {}) {
        try {
            ctx.setSuspended(false, false);
            auto v = this->call(ctx, args);
            ctx.FinishOneCall();
            return v;
        } catch (std::runtime_error& e) {
            if (!ctx.quietSandboxErrors) {
                std::wcout << L"脚本函数: " << CUTF8::UTF8ToUTF16(name) << L" 运行失败: " << CUTF8::UTF8ToUTF16(e.what()) << std::endl;
            }
            throw;
        }
    }

    // 全部执行
    Value step_all(Context& ctx, const std::vector<Value>& args = {}) {
        Value result;
        int iterations = 0;
        do {
            result = this->step(ctx, args);
            if (++iterations > 1000) {
                throw std::runtime_error("Script execution timeout: " + name);
            }
        } while (ctx.isSuspended());
        
        return result;
    }

    
    Value call(Context& ctx, const std::vector<Value>& args) {
        Context::CallFrameGuard frameGuard(ctx, name,
                                           ctx.currentStatementLine,
                                           this->sourceLine);
        if (isGlobalMode) {
            // 全局模式：不创建新作用域，在当前作用域执行
            for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
                ctx.setVariable(params[i], args[i]);
            }
            
            bool oldReturned = ctx.hasReturned;
            ctx.hasReturned = false;
            
            body->eval(ctx);

            if (ctx.isSuspended()) {
                return ctx.yieldValue;
            }

            Value result = ctx.returnValue;
            
            ctx.hasReturned = oldReturned;
            return result;
        } else {
            // 函数模式：创建独立作用域，并按调用帧保存返回值。
            Context::CallDepthGuard depthGuard(ctx);
            ctx.pushScope();
            auto frame = ctx.getInsideScops();
            if (!frame->functionCallInitialized) {
                frame->functionCallInitialized = true;
                frame->savedHasReturned = ctx.hasReturned;
                frame->savedReturnValue = ctx.returnValue;
                ctx.returnValue = Value();
            }

            for (size_t i = 0; i < params.size() && i < args.size(); ++i) {
                ctx.setVariable(params[i], args[i]);
            }

            ctx.hasReturned = false;
            body->eval(ctx);

            if (ctx.isSuspended()) return ctx.yieldValue;

            Value result = ctx.returnValue;
            ctx.hasReturned = frame->savedHasReturned;
            ctx.returnValue = frame->savedReturnValue;
            frame->functionCallInitialized = false;
            ctx.popScope();
            return result;
        }
    }
};

// CallExpr实现
inline Value CallExpr::eval(Context& ctx) {
    // 查找绑定的函数
    auto boundFunc = ctx.getBoundFunction(funcName);
    
    if (!boundFunc) {
        throw std::runtime_error("Function not found: " + funcName);
    }
    ctx.pushScope();

    auto is = ctx.getInsideScops();

    Value lastValue;
    // 评估参数
    for (is->insideIndex = is->lastExecutedIndex; is->insideIndex < args.size(); ++is->insideIndex) {

        lastValue = args[is->insideIndex]->eval(ctx);

        if (ctx.isSuspended()) {
            is->lastExecutedIndex = is->insideIndex;
            return lastValue;
        }

        is->argValues.push_back(lastValue);

        is->lastExecutedIndex = is->insideIndex + 1;
    }


    // 根据函数类型调用
    switch (boundFunc->type) {
        case BoundFunctionType::SCRIPT_FUNCTION:
            // 调用脚本函数
            lastValue = boundFunc->scriptFunc->call(ctx, is->argValues);
            break;
            
        case BoundFunctionType::ASYNC_STATIC:
        case BoundFunctionType::ASYNC_MEMBER:
            // 调用异步函数（类似 AsyncCallExpr 的逻辑）
            lastValue = this->callAsyncFunction(ctx, boundFunc->asyncCallback, is->argValues);
            break;
            
        default:
            throw std::runtime_error("Unknown function type");
    }

    if (ctx.isSuspended()) {
        return lastValue;
    }

    // 全部执行完成，重置状态
    is->lastExecutedIndex = 0;

    ctx.popScope();

    return lastValue;
}

// 异步函数调用逻辑（从 AsyncCallExpr 提取）
inline Value CallExpr::callAsyncFunction(Context& ctx, AsyncCallback callback, const std::vector<Value>& argValues) {
    // 如果从挂起状态恢复
    if (!ctx.isFinished() && ctx.currentAsyncTask && ctx.suspendedNode.get() == this) {
        bool stillRunning = ctx.currentAsyncTask->resume();
        
        if (stillRunning) {
            ctx.setSuspended(true);
            return ctx.currentAsyncTask->current_value();
        } else {
            Value result = ctx.currentAsyncTask->current_value();
            ctx.setSuspended(false);
            ctx.suspendedNode = nullptr;
            ctx.currentAsyncTask = nullptr;
            ctx.currentAsyncCallback = nullptr;
            return result;
        }
    }

    // 首次执行，创建新任务。回调副本保存在 Context 中，协程挂起期间不得销毁。
    if (!ctx.inspector) {
        ctx.inspector = std::make_shared<RuntimeInspector>(&ctx, nullptr, nullptr);
    }
    auto held = std::make_shared<AsyncCallback>(std::move(callback));
    auto task = std::make_shared<AsyncTask>((*held)(*ctx.inspector, argValues));

    // 启动协程
    bool stillRunning = task->resume();

    if (stillRunning) {
        // 需要挂起
        ctx.setSuspended(true);
        ctx.suspendedNode = std::shared_ptr<Node>(this, [](Node*){});
        ctx.currentAsyncTask = task;
        ctx.currentAsyncCallback = held;
        return task->current_value();
    } else {
        // 直接完成
        ctx.setSuspended(false);
        ctx.currentAsyncCallback = nullptr;
        return task->current_value();
    }
}

// RETURN语句
class ReturnStmt : public Statement {
public:
    std::shared_ptr<Expression> expr;
    ReturnStmt(std::shared_ptr<Expression> e) : expr(e) {}
    
    Value eval(Context& ctx) override {
        ctx.returnValue = expr ? expr->eval(ctx) : Value(0);
        ctx.hasReturned = true;
        return ctx.returnValue;
    }
};

// YIELD语句 - 用于脚本函数中的协程行为
class YieldStmt : public Statement {
public:
    std::shared_ptr<Expression> expr;
    YieldStmt(std::shared_ptr<Expression> e) : expr(e) {}
    
    Value eval(Context& ctx) override {
        // 计算yield的值
        Value yieldValue = expr ? expr->eval(ctx) : Value(0);
        
        // 获取当前作用域的执行状态
        auto is = ctx.getInsideScops();
        
        // 推进执行位置到下一条语句（yield执行完毕后应该继续下一条）
        ++is->insideIndex;
        
        // 设置挂起状态
        ctx.setSuspended(true);
        ctx.yieldValue = yieldValue;
        
        // 返回yield的值
        return yieldValue;
    }
};

// BREAK语句
class BreakStmt : public Statement {
public:
    Value eval(Context& ctx) override {
        ctx.breakFlag = true;
        return Value(0);
    }
};

// CONTINUE语句
class ContinueStmt : public Statement {
public:
    Value eval(Context& ctx) override {
        ctx.continueFlag = true;
        return Value(0);
    }
};

// IMPORT语句 - 导入外部文件内容
class ImportStmt : public Statement {
public:
    std::string filePath;
    std::shared_ptr<BlockStmt> importedBlock;
    
    ImportStmt(const std::string& path) : filePath(path), importedBlock(nullptr) {}
    
    Value eval(Context& ctx) override {
        if (importedBlock) {
            return importedBlock->eval(ctx);
        }
        return Value(0);
    }
};

// 表达式语句
class ExprStmt : public Statement {
public:
    std::shared_ptr<Expression> expr;
    ExprStmt(std::shared_ptr<Expression> e) : expr(e) {}
    Value eval(Context& ctx) override { return expr->eval(ctx); }
};

// 数组大小表达式
class ArraySizeExpr : public Expression {
public:
    std::shared_ptr<Expression> array;
    
    ArraySizeExpr(std::shared_ptr<Expression> arr) : array(arr) {}
    
    Value eval(Context& ctx) override {
        Value arr = array->eval(ctx);
        return Value(static_cast<int>(arr.size()));
    }
};

// 数组Push语句
class ArrayPushStmt : public Statement {
public:
    std::string arrayName;
    std::shared_ptr<Expression> value;
    
    ArrayPushStmt(const std::string& name, std::shared_ptr<Expression> val)
        : arrayName(name), value(val) {}
    
    Value eval(Context& ctx) override {
        Value val = value->eval(ctx);
        if (ctx.isSuspended()) return val;
        auto& arr = ctx.mutableVariable(arrayName);
        if (ctx.maxContainerElements > 0 && arr.type == Value::Type::ARRAY &&
            arr.size() >= ctx.maxContainerElements) {
            throw std::runtime_error("Script container quota exceeded");
        }
        arr.push(val);
        ctx.checkValueQuota(arr);
        return val;
    }
};

// 数组Set语句
class ArraySetStmt : public Statement {
public:
    std::string arrayName;
    std::shared_ptr<Expression> index;
    std::shared_ptr<Expression> value;
    
    ArraySetStmt(const std::string& name, std::shared_ptr<Expression> idx, 
                 std::shared_ptr<Expression> val)
        : arrayName(name), index(idx), value(val) {}
    
    Value eval(Context& ctx) override {
        int idx = index->eval(ctx).asInt();
        Value val = value->eval(ctx);
        if (ctx.isSuspended()) return val;
        ctx.mutableVariable(arrayName).at(idx) = val;
        return val;
    }
};

// 映射大小表达式
class MapSizeExpr : public Expression {
public:
    std::shared_ptr<Expression> map;
    
    MapSizeExpr(std::shared_ptr<Expression> m) : map(m) {}
    
    Value eval(Context& ctx) override {
        Value m = map->eval(ctx);
        return Value(static_cast<int>(m.size()));
    }
};

// 映射Get表达式
class MapGetExpr : public Expression {
public:
    std::shared_ptr<Expression> map;
    std::string key;
    
    MapGetExpr(std::shared_ptr<Expression> m, const std::string& k)
        : map(m), key(k) {}
    
    Value eval(Context& ctx) override {
        Value m = map->eval(ctx);
        if (const Value* found = m.find(key)) return *found;
        return Value();
    }
};

// 映射Set语句
class MapSetStmt : public Statement {
public:
    std::string mapName;
    std::string key;
    std::shared_ptr<Expression> value;
    
    MapSetStmt(const std::string& name, const std::string& k, 
               std::shared_ptr<Expression> val)
        : mapName(name), key(k), value(val) {}
    
    Value eval(Context& ctx) override {
        Value val = value->eval(ctx);
        if (ctx.isSuspended()) return val;
        auto& m = ctx.mutableVariable(mapName);
        m.set(key, val);
        ctx.checkValueQuota(m);
        return val;
    }
};

// 映射Has表达式
class MapHasExpr : public Expression {
public:
    std::shared_ptr<Expression> map;
    std::string key;
    
    MapHasExpr(std::shared_ptr<Expression> m, const std::string& k)
        : map(m), key(k) {}
    
    Value eval(Context& ctx) override {
        Value m = map->eval(ctx);
        return Value(m.has(key) ? 1 : 0);
    }
};

// 映射Delete语句
class MapDeleteStmt : public Statement {
public:
    std::string mapName;
    std::string key;
    
    MapDeleteStmt(const std::string& name, const std::string& k)
        : mapName(name), key(k) {}
    
    Value eval(Context& ctx) override {
        if (ctx.mutableVariable(mapName).type == Value::Type::MAP) {
            ctx.mutableVariable(mapName).erase(key);
        }
        return Value(0);
    }
};

// 修改PrintStmt，支持打印任意表达式
class PrintStmt : public Statement {
public:
    std::shared_ptr<Expression> expr; // 改为表达式
    std::string varName; // 保留用于兼容
    bool isExpression;
    
    // 构造函数1：变量名
    PrintStmt(const std::string& name) 
        : varName(name), isExpression(false) {}
    
    // 构造函数2：表达式
    PrintStmt(std::shared_ptr<Expression> e) 
        : expr(e), isExpression(true) {}
    
    Value eval(Context& ctx) override {
        MSConsole::Green();
        Value v;
        
        if (isExpression) {
            v = expr->eval(ctx);
        } else {
            if (ctx.hasVariable(varName)) {
                v = ctx.getVariable(varName);
            } else {
                std::wcout << L"\"" << CUTF8::UTF8ToUTF16(varName) << L"\"" << std::endl;
                return Value(0);
            }
        }
        
        std::wcout << CUTF8::UTF8ToUTF16(v.asString()) << std::endl;
        MSConsole::White();
        return v;
    }
};

// 新增：赋值语句（不创建新变量）
class AssignStmt : public Statement {
public:
    std::string varName;
    std::shared_ptr<Expression> expr;
    
    AssignStmt(const std::string& name, std::shared_ptr<Expression> e)
        : varName(name), expr(e) {}
    
    Value eval(Context& ctx) override {
        Value v = expr->eval(ctx);
        if (ctx.isSuspended()) return v;
        ctx.checkValueQuota(v);
        // 使用updateVariable，会查找现有变量或创建新变量
        ctx.updateVariable(varName, v);
        return v;
    }
};

// 数组索引赋值语句
class ArrayIndexAssignStmt : public Statement {
public:
    std::string arrayName;
    std::shared_ptr<Expression> index;
    std::shared_ptr<Expression> value;
    
    ArrayIndexAssignStmt(const std::string& name, 
                         std::shared_ptr<Expression> idx,
                         std::shared_ptr<Expression> val)
        : arrayName(name), index(idx), value(val) {}
    
    Value eval(Context& ctx) override {
        int idx = index->eval(ctx).asInt();
        Value val = value->eval(ctx);
        if (ctx.isSuspended()) return val;
        auto& arr = ctx.mutableVariable(arrayName);

        if (arr.type != Value::Type::ARRAY) {
            throw std::runtime_error("Cannot index non-array type");
        }

        if (idx < 0 || idx >= static_cast<int>(arr.array().size())) {
            throw std::runtime_error("Array index out of bounds");
        }

        arr.array()[idx] = val;
        return val;
    }
};

// 更通用的索引赋值语句（支持 arr[0] 和 map.key）
class IndexedAssignStmt : public Statement {
public:
    std::string baseName;
    std::vector<std::shared_ptr<Expression>> indices;
    std::shared_ptr<Expression> value;
    
    IndexedAssignStmt(const std::string& name,
                      const std::vector<std::shared_ptr<Expression>>& idx,
                      std::shared_ptr<Expression> val)
        : baseName(name), indices(idx), value(val) {}
    
    Value eval(Context& ctx) override {
        Value val = value->eval(ctx);

        // 如果只有一层索引
        if (indices.size() == 1) {
            Value indexVal = indices[0]->eval(ctx);
            if (ctx.isSuspended()) return val;
            auto& base = ctx.mutableVariable(baseName);

            if (base.type == Value::Type::ARRAY) {
                int idx = indexVal.asInt();
                if (idx < 0 || idx >= static_cast<int>(base.array().size())) {
                    throw std::runtime_error("Array index out of bounds");
                }
                base.array()[idx] = val;
            } else if (base.type == Value::Type::MAP) {
                std::string key = indexVal.asString();
                base.map()[key] = val;
                ctx.checkValueQuota(base);
            } else {
                throw std::runtime_error("Cannot index non-array/map type");
            }

            return val;
        }
        
        // 多层索引（如 arr[0][1] = value）
        // 暂时不支持，抛出错误
        throw std::runtime_error("Multi-level indexing assignment not supported yet");
    }
};

// ==================== 构建器 ====================
class ScriptBuilder {
public:
    std::shared_ptr<BlockStmt> root;
    std::vector<std::shared_ptr<BlockStmt>> blockStack;
    std::vector<std::shared_ptr<IfStmt>> ifStack;
    std::vector<std::shared_ptr<SwitchStmt>> switchStack;
    std::vector<std::shared_ptr<WhileStmt>> whileStack;
    std::vector<std::shared_ptr<ForStmt>> forStack;
    std::vector<std::shared_ptr<ForInStmt>> forinStack;
    std::vector<std::shared_ptr<FunctionNode>> funcStack;
    
    enum class BlockType {
        ROOT, IF_THEN, IF_ELSE, WHILE, FOR, FORIN, FUNCTION,
        SWITCH_CASE, SWITCH_DEFAULT  // 新增
    };
    std::vector<BlockType> blockTypeStack;
    
    ScriptBuilder() {
        root = std::make_shared<BlockStmt>();
        root->createScope = false; // 根块不创建作用域
        blockStack.push_back(root);
        blockTypeStack.push_back(BlockType::ROOT);
    }
    
    void addStatement(std::shared_ptr<Node> stmt) {
        if (!blockStack.empty()) {
            blockStack.back()->addStatement(stmt);
        }
    }
    
    // 重载：添加表达式语句并返回表达式（用于智能 ASYNC 宏）
    std::shared_ptr<Expression> addStatement(std::shared_ptr<ExprStmt> exprStmt) {
        if (!blockStack.empty()) {
            blockStack.back()->addStatement(exprStmt);
        }
        return exprStmt->expr;
    }
    
    // 导入脚本文件（用于 IMPORT 宏）
    void importScript(const std::string& filePath, const std::string& baseDir = ""); 
    
    void endBlock() {
        if (blockStack.size() > 1) {
            BlockType type = blockTypeStack.back();
            blockTypeStack.pop_back();
            blockStack.pop_back();
            
            if (type == BlockType::IF_THEN && !ifStack.empty()) {
                // IF块结束，但可能还有ELSE
            } else if (type == BlockType::IF_ELSE && !ifStack.empty()) {
                ifStack.pop_back();
            } else if (type == BlockType::WHILE && !whileStack.empty()) {
                whileStack.pop_back();
            } else if (type == BlockType::FOR && !forStack.empty()) {
                forStack.pop_back();
            } else if (type == BlockType::FORIN && !forinStack.empty()) {
                forinStack.pop_back();
            } else if (type == BlockType::FUNCTION && !funcStack.empty()) {
                funcStack.pop_back();
            } else if (type == BlockType::SWITCH_CASE) {
                // CASE块结束，但SWITCH可能还有更多CASE
            } else if (type == BlockType::SWITCH_DEFAULT) {
                // DEFAULT块结束，SWITCH也应该结束
                if (!switchStack.empty()) {
                    switchStack.pop_back();
                }
            }            
        }
    }
    
    // 执行脚本（支持恢复执行）
    Value step(Context& ctx) {
        ctx.setSuspended(false, false);
        auto v = root->eval(ctx);
        ctx.FinishOneCall();
        return v;
    }
    
    // 持续执行直到完成（自动处理挂起）
    Value execUntilComplete(Context& ctx, int maxIterations = 1000) {
        Value result;
        int iterations = 0;
        
        do {
            result = step(ctx);
            iterations++;
            
            if (iterations >= maxIterations) {
                throw std::runtime_error("Max iterations reached - possible infinite async loop");
            }
        } while (ctx.isSuspended());
        
        return result;
    }
};

static ScriptBuilder* g_builder = nullptr;

inline ScriptBuilder* Cur() {
    return g_builder;
}

// 前向声明
class ExprWrapper;

// ==================== 智能表达式包装器 ====================
// 用于 ASYNC/ASYNC_MEM 等宏，可以自动适配两种场景：
// 1. 作为表达式使用（LET中）- 不添加语句
// 2. 作为语句使用（单独调用）- 析构时自动添加语句
class SmartExprWrapper {
private:
    std::shared_ptr<Expression> expr;
    mutable bool used = false;  // 是否被使用过
    
public:
    SmartExprWrapper(std::shared_ptr<Expression> e) : expr(e) {}
    
    // 转换为 ExprWrapper 时标记为已使用（实现延后）
    operator ExprWrapper() const;
    
    // 获取表达式（用于 LET 等宏）
    std::shared_ptr<Expression> getExpr() const {
        used = true;
        return expr;
    }
    
    // 析构时，如果没被使用，自动添加为语句
    ~SmartExprWrapper() {
        if (!used && expr && g_builder) {
            g_builder->addStatement(std::make_shared<ExprStmt>(expr));
        }
    }
    
    // 禁止拷贝，只允许移动
    SmartExprWrapper(const SmartExprWrapper&) = delete;
    SmartExprWrapper& operator=(const SmartExprWrapper&) = delete;
    SmartExprWrapper(SmartExprWrapper&& other) noexcept 
        : expr(std::move(other.expr)), used(other.used) {
        other.used = true;  // 标记源对象为已使用，避免重复添加
    }
    SmartExprWrapper& operator=(SmartExprWrapper&&) = delete;
};

// ==================== 表达式包装器 ====================
class ExprWrapper {
public:
    std::shared_ptr<Expression> expr;
    
    ExprWrapper(std::shared_ptr<Expression> e) : expr(e) {}
    ExprWrapper(int v) : expr(std::make_shared<LiteralExpr>(Value(v))) {}
    ExprWrapper(double v) : expr(std::make_shared<LiteralExpr>(Value(v))) {}
    ExprWrapper(const std::string& v) : expr(std::make_shared<LiteralExpr>(Value(v))) {}
    ExprWrapper(const char* v) : expr(std::make_shared<LiteralExpr>(Value(std::string(v)))) {}
    ExprWrapper(const Value& v) : expr(std::make_shared<LiteralExpr>(v)) {}
    
    operator std::shared_ptr<Expression>() const { return expr; }
    
    // 算术运算符
    ExprWrapper operator+(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "+", other.expr));
    }
    ExprWrapper operator-(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "-", other.expr));
    }
    ExprWrapper operator*(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "*", other.expr));
    }
    ExprWrapper operator/(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "/", other.expr));
    }
    ExprWrapper operator%(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "%", other.expr));
    }
    
    // 比较运算符
    ExprWrapper operator>(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, ">", other.expr));
    }
    ExprWrapper operator<(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "<", other.expr));
    }
    ExprWrapper operator>=(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, ">=", other.expr));
    }
    ExprWrapper operator<=(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "<=", other.expr));
    }
    ExprWrapper operator==(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "==", other.expr));
    }
    ExprWrapper operator!=(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "!=", other.expr));
    }
    
    // 逻辑运算符
    ExprWrapper operator&&(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "&&", other.expr));
    }
    ExprWrapper operator||(const ExprWrapper& other) const {
        return ExprWrapper(std::make_shared<BinaryExpr>(expr, "||", other.expr));
    }
    
    // 逻辑非运算符（一元）
    ExprWrapper operator!() const {
        return ExprWrapper(std::make_shared<UnaryExpr>("!", expr));
    }
    
    // 数组访问
    ExprWrapper operator[](const ExprWrapper& index) const {
        return ExprWrapper(std::make_shared<ArrayAccessExpr>(expr, index.expr));
    }
};

// ==================== Token定义 ====================
enum class TokenType {
    // 关键字
    s_START, s_END, s_LET, s_IF, s_ELSE, s_SWITCH, s_CASE, s_DEFAULT,
    s_WHILE, s_FOR, s_FORIN, s_FUNC, s_RETURN, s_YIELD, s_BREAK, s_CONTINUE,
    s_ASYNC, s_PRINT, s_IMPORT,
    
    // 新增：环境操作关键字
    s_ENV_CREATE, s_ENV_DELETE, s_ENV_HAS, s_ENV_LIST, s_ENV_GET, s_ENV_SET,
    s_ENV_SWITCH, s_ENV_ADD_INT, s_ENV_ADD_DOUBLE, s_ENV_ADD_STR,
    s_ENV_HAS_ATTR, s_ENV_GET_INT, s_ENV_GET_DOUBLE, s_ENV_GET_STR,
    s_ENV_SET_INT, s_ENV_SET_DOUBLE, s_ENV_SET_STR, s_ENV_DEL_ATTR,
    s_ENV_LIST_ATTRS, s_ENV_GET_NAME, s_ENV_SET_NAME, s_ENV_GET_DESC,
    s_ENV_SET_DESC, s_ENV_GET_PATH, s_ENV_SWITCH_PARENT, s_ENV_SWITCH_PATH,
    s_ENV_LIST_TREE, s_ENV_FIND,

    // 标识符和字面量
    IDENTIFIER, NUMBER, STRING,
    
    // 运算符
    PLUS, MINUS, STAR, SLASH, PERCENT,
    EQUAL, EQUAL_EQUAL, NOT_EQUAL, BANG,
    LESS, LESS_EQUAL, GREATER, GREATER_EQUAL,
    AND, OR,
    
    // 分隔符
    LPAREN, RPAREN, LBRACKET, RBRACKET, LBRACE, RBRACE, COMMA, COLON,
    
    // 其他
    NEWLINE, END_OF_FILE, UNKNOWN
};

struct Token {
    TokenType type;
    std::string value;
    int line;
    int column;
    
    Token(TokenType t = TokenType::UNKNOWN, const std::string& v = "", int l = 0, int c = 0)
        : type(t), value(v), line(l), column(c) {}
};

// ==================== 词法分析器 ====================
class Lexer {
private:
    std::string source;
    size_t position = 0;
    int line = 1;
    int column = 1;
    
    static inline dic<str, TokenType> keywords = {
        {"start", TokenType::s_START},
        {"end", TokenType::s_END},
        {"let", TokenType::s_LET},
        {"if", TokenType::s_IF},
        {"else", TokenType::s_ELSE},
        {"switch", TokenType::s_SWITCH},
        {"case", TokenType::s_CASE},
        {"default", TokenType::s_DEFAULT},
        {"while", TokenType::s_WHILE},
        {"for", TokenType::s_FOR},
        {"forin", TokenType::s_FORIN},
        {"func", TokenType::s_FUNC},
        {"return", TokenType::s_RETURN},
        {"yield", TokenType::s_YIELD},
        {"break", TokenType::s_BREAK},
        {"continue", TokenType::s_CONTINUE},
        {"async", TokenType::s_ASYNC},
        {"print", TokenType::s_PRINT},
        {"import", TokenType::s_IMPORT},

        // 环境操作关键字
        {"env_create", TokenType::s_ENV_CREATE},
        {"env_delete", TokenType::s_ENV_DELETE},
        {"env_has", TokenType::s_ENV_HAS},
        {"env_list", TokenType::s_ENV_LIST},
        {"env_get", TokenType::s_ENV_GET},
        {"env_set", TokenType::s_ENV_SET},
        {"env_switch", TokenType::s_ENV_SWITCH},
        {"env_add_int", TokenType::s_ENV_ADD_INT},
        {"env_add_double", TokenType::s_ENV_ADD_DOUBLE},
        {"env_add_str", TokenType::s_ENV_ADD_STR},
        {"env_has_attr", TokenType::s_ENV_HAS_ATTR},
        {"env_get_int", TokenType::s_ENV_GET_INT},
        {"env_get_double", TokenType::s_ENV_GET_DOUBLE},
        {"env_get_str", TokenType::s_ENV_GET_STR},
        {"env_set_int", TokenType::s_ENV_SET_INT},
        {"env_set_double", TokenType::s_ENV_SET_DOUBLE},
        {"env_set_str", TokenType::s_ENV_SET_STR},
        {"env_del_attr", TokenType::s_ENV_DEL_ATTR},
        {"env_list_attrs", TokenType::s_ENV_LIST_ATTRS},
        {"env_get_name", TokenType::s_ENV_GET_NAME},
        {"env_set_name", TokenType::s_ENV_SET_NAME},
        {"env_get_desc", TokenType::s_ENV_GET_DESC},
        {"env_set_desc", TokenType::s_ENV_SET_DESC},
        {"env_get_path", TokenType::s_ENV_GET_PATH},
        {"env_switch_parent", TokenType::s_ENV_SWITCH_PARENT},
        {"env_switch_path", TokenType::s_ENV_SWITCH_PATH},
        {"env_list_tree", TokenType::s_ENV_LIST_TREE},
        {"env_find", TokenType::s_ENV_FIND}        
    };
    
    char peek(int offset = 0) const {
        size_t pos = position + offset;
        return pos < source.size() ? source[pos] : '\0';
    }
    
    char advance() {
        char c = peek();
        if (c == '\n') {
            line++;
            column = 1;
        } else {
            column++;
        }
        position++;
        return c;
    }
    
    void skipWhitespace() {
        while (peek() == ' ' || peek() == '\t' || peek() == '\r') {
            advance();
        }
    }
    
    void skipComment() {
        if (peek() == '/' && peek(1) == '/') {
            // 单行注释
            while (peek() != '\n' && peek() != '\0') {
                advance();
            }
        } else if (peek() == '/' && peek(1) == '*') {
            // 多行注释
            advance(); // /
            advance(); // *
            while (true) {
                if (peek() == '\0') break;
                if (peek() == '*' && peek(1) == '/') {
                    advance(); // *
                    advance(); // /
                    break;
                }
                advance();
            }
        } else if (peek() == '#') {
            // Python风格单行注释
            while (peek() != '\n' && peek() != '\0') {
                advance();
            }
        } else if (peek() == '-' && peek(1) == '-') {
            // Lua风格单行注释
            while (peek() != '\n' && peek() != '\0') {
                advance();
            }
        }
    }
    
    Token readString() {
        int startLine = line;
        int startColumn = column;
        char quote = advance(); // ' 或 "
        std::string value;
        
        // 支持多行字符串：继续解析直到遇到匹配的引号
        while (peek() != quote && peek() != '\0') {
            if (peek() == '\\') {
                advance();
                char escaped = advance();
                switch (escaped) {
                    case 'n': value += '\n'; break;
                    case 't': value += '\t'; break;
                    case 'r': value += '\r'; break;
                    case '\\': value += '\\'; break;
                    case '\"': value += '\"'; break;
                    case '\'': value += '\''; break;
                    default: value += escaped; break;
                }
            } else {
                // 允许字符串中包含换行符（多行字符串支持）
                value += advance();
            }
        }
        
        if (peek() == quote) {
            advance();
        }
        
        return Token(TokenType::STRING, value, startLine, startColumn);
    }
    
    Token readNumber() {
        int startLine = line;
        int startColumn = column;
        std::string value;
        
        while (std::isdigit(peek()) || peek() == '.') {
            value += advance();
        }
        
        return Token(TokenType::NUMBER, value, startLine, startColumn);
    }
    
    Token readIdentifier() {
        int startLine = line;
        int startColumn = column;
        std::string value;
        
        while (std::isalnum(peek()) || peek() == '_') {
            value += advance();
        }
        
        // 检查是否为关键字
        auto it = keywords.find(value);
        if (it != keywords.end()) {
            return Token(it->second, value, startLine, startColumn);
        }
        
        return Token(TokenType::IDENTIFIER, value, startLine, startColumn);
    }
    
public:
    Lexer(const std::string& src) : source(src) {}
    
    Token nextToken() {
        skipWhitespace();
        
        // 跳过注释
        while (peek() == '#' || (peek() == '-' && peek(1) == '-') || (peek() == '/' && (peek(1) == '/' || peek(1) == '*'))) {
            skipComment();
            skipWhitespace();
        }
        
        int startLine = line;
        int startColumn = column;
        
        char c = peek();
        
        // EOF
        if (c == '\0') {
            return Token(TokenType::END_OF_FILE, "", startLine, startColumn);
        }
        
        // 换行
        if (c == '\n') {
            advance();
            return Token(TokenType::NEWLINE, "\\n", startLine, startColumn);
        }
        
        // 字符串
        if (c == '"' || c == '\'') {
            return readString();
        }
        
        // 数字
        if (std::isdigit(c)) {
            return readNumber();
        }
        
        // 标识符或关键字
        if (std::isalpha(c) || c == '_') {
            return readIdentifier();
        }
        
        // 运算符和分隔符
        advance();
        switch (c) {
            case '+': return Token(TokenType::PLUS, "+", startLine, startColumn);
            case '-': return Token(TokenType::MINUS, "-", startLine, startColumn);
            case '*': return Token(TokenType::STAR, "*", startLine, startColumn);
            case '/': return Token(TokenType::SLASH, "/", startLine, startColumn);
            case '%': return Token(TokenType::PERCENT, "%", startLine, startColumn);
            case '(': return Token(TokenType::LPAREN, "(", startLine, startColumn);
            case ')': return Token(TokenType::RPAREN, ")", startLine, startColumn);
            case '[': return Token(TokenType::LBRACKET, "[", startLine, startColumn);
            case ']': return Token(TokenType::RBRACKET, "]", startLine, startColumn);
            case '{': return Token(TokenType::LBRACE, "{", startLine, startColumn);
            case '}': return Token(TokenType::RBRACE, "}", startLine, startColumn);
            case ',': return Token(TokenType::COMMA, ",", startLine, startColumn);
            case ':': return Token(TokenType::COLON, ":", startLine, startColumn);
            case '=':
                if (peek() == '=') {
                    advance();
                    return Token(TokenType::EQUAL_EQUAL, "==", startLine, startColumn);
                }
                return Token(TokenType::EQUAL, "=", startLine, startColumn);
            case '!':
                if (peek() == '=') {
                    advance();
                    return Token(TokenType::NOT_EQUAL, "!=", startLine, startColumn);
                }
                return Token(TokenType::BANG, "!", startLine, startColumn);
            case '<':
                if (peek() == '=') {
                    advance();
                    return Token(TokenType::LESS_EQUAL, "<=", startLine, startColumn);
                }
                return Token(TokenType::LESS, "<", startLine, startColumn);
            case '>':
                if (peek() == '=') {
                    advance();
                    return Token(TokenType::GREATER_EQUAL, ">=", startLine, startColumn);
                }
                return Token(TokenType::GREATER, ">", startLine, startColumn);
            case '&':
                if (peek() == '&') {
                    advance();
                    return Token(TokenType::AND, "&&", startLine, startColumn);
                }
                return Token(TokenType::UNKNOWN, "&", startLine, startColumn);
            case '|':
                if (peek() == '|') {
                    advance();
                    return Token(TokenType::OR, "||", startLine, startColumn);
                }
                return Token(TokenType::UNKNOWN, "|", startLine, startColumn);
            default:
                return Token(TokenType::UNKNOWN, std::string(1, c), startLine, startColumn);
        }
    }
    
    std::vector<Token> tokenize() {
        std::vector<Token> tokens;
        Token token;
        
        do {
            token = nextToken();
            // 忽略换行符（可选）
            if (token.type != TokenType::NEWLINE) {
                tokens.push_back(token);
            }
        } while (token.type != TokenType::END_OF_FILE);
        
        return tokens;
    }
};

// ==================== 语法分析器 ====================
class Parser {
private:
    std::vector<Token> tokens;
    size_t position = 0;
    std::string sourceCode; // 保存源代码用于错误提示
    std::vector<std::string> sourceLines; // 分行保存源代码
    
    Token peek(int offset = 0) const {
        size_t pos = position + offset;
        return pos < tokens.size() ? tokens[pos] : Token(TokenType::END_OF_FILE);
    }
    
    Token advance() {
        return position < tokens.size() ? tokens[position++] : Token(TokenType::END_OF_FILE);
    }
    
    bool match(TokenType type) {
        if (peek().type == type) {
            advance();
            return true;
        }
        return false;
    }
    
    // 获取错误上下文代码
    std::string getErrorContext(int errorLine, int contextLines = 10) const {
        if (sourceLines.empty()) return "";
        
        std::string context;
        int startLine = (std::max)(1, errorLine - contextLines);
        int endLine = (std::min)((int)sourceLines.size(), errorLine);
        
        for (int i = startLine; i <= endLine; i++) {
            context += "Line " + std::to_string(i) + ": " + sourceLines[i - 1] + "\n";
        }
        
        return context;
    }
    
    Token expect(TokenType type, const std::string& message = "") {
        if (peek().type != type) {
            std::string errorMsg = "Parse error at line " + std::to_string(peek().line) + 
                                   ": Expected " + message + ", got " + peek().value;
            
            // 添加代码上下文
            std::string context = getErrorContext(peek().line);
            if (!context.empty()) {
                errorMsg += "\n\nCode context:\n" + context;
            }
            
            throw std::runtime_error(errorMsg);
        }
        return advance();
    }
    
    // ==================== 表达式解析 ====================
    
    std::shared_ptr<Expression> parseExpression() {
        return parseLogicalOr();
    }
    
    std::shared_ptr<Expression> parseLogicalOr() {
        auto left = parseLogicalAnd();
        
        while (peek().type == TokenType::OR) {
            advance();
            auto right = parseLogicalAnd();
            left = std::make_shared<BinaryExpr>(left, "||", right);
        }
        
        return left;
    }
    
    std::shared_ptr<Expression> parseLogicalAnd() {
        auto left = parseEquality();
        
        while (peek().type == TokenType::AND) {
            advance();
            auto right = parseEquality();
            left = std::make_shared<BinaryExpr>(left, "&&", right);
        }
        
        return left;
    }
    
    std::shared_ptr<Expression> parseEquality() {
        auto left = parseComparison();
        
        while (peek().type == TokenType::EQUAL_EQUAL || peek().type == TokenType::NOT_EQUAL) {
            std::string op = peek().value;
            advance();
            auto right = parseComparison();
            left = std::make_shared<BinaryExpr>(left, op, right);
        }
        
        return left;
    }
    
    std::shared_ptr<Expression> parseComparison() {
        auto left = parseAddition();
        
        while (peek().type == TokenType::LESS || peek().type == TokenType::LESS_EQUAL ||
               peek().type == TokenType::GREATER || peek().type == TokenType::GREATER_EQUAL) {
            std::string op = peek().value;
            advance();
            auto right = parseAddition();
            left = std::make_shared<BinaryExpr>(left, op, right);
        }
        
        return left;
    }
    
    std::shared_ptr<Expression> parseAddition() {
        auto left = parseMultiplication();
        
        while (peek().type == TokenType::PLUS || peek().type == TokenType::MINUS) {
            std::string op = peek().value;
            advance();
            auto right = parseMultiplication();
            left = std::make_shared<BinaryExpr>(left, op, right);
        }
        
        return left;
    }
    
    std::shared_ptr<Expression> parseMultiplication() {
        auto left = parseUnary();
        
        while (peek().type == TokenType::STAR || peek().type == TokenType::SLASH || 
               peek().type == TokenType::PERCENT) {
            std::string op = peek().value;
            advance();
            auto right = parseUnary();
            left = std::make_shared<BinaryExpr>(left, op, right);
        }
        
        return left;
    }
    
    std::shared_ptr<Expression> parseUnary() {
        if (peek().type == TokenType::MINUS || peek().type == TokenType::BANG) {
            std::string op = peek().value;
            advance();
            return std::make_shared<UnaryExpr>(op, parseUnary());
        }
        if (peek().type == TokenType::PLUS) {
            advance();
            return parseUnary();
        }
        return parsePostfix();
    }
    
    std::shared_ptr<Expression> parsePostfix() {
        auto expr = parsePrimary();
        
        while (true) {
            // 数组访问 arr[index]
            if (peek().type == TokenType::LBRACKET) {
                advance();
                auto index = parseExpression();
                expect(TokenType::RBRACKET, "]");
                expr = std::make_shared<ArrayAccessExpr>(expr, index);
            }
            // 函数调用 func(args)
            else if (peek().type == TokenType::LPAREN) {
                advance();
                std::vector<std::shared_ptr<Expression>> args;
                
                if (peek().type != TokenType::RPAREN) {
                    args.push_back(parseExpression());
                    while (match(TokenType::COMMA)) {
                        args.push_back(parseExpression());
                    }
                }
                
                expect(TokenType::RPAREN, ")");
                
                // 判断是函数调用还是async调用
                if (auto varExpr = std::dynamic_pointer_cast<VarExpr>(expr)) {
                    auto callExpr = std::make_shared<CallExpr>(varExpr->name);
                    for (auto& arg : args) {
                        callExpr->addArg(arg);
                    }
                    expr = callExpr;
                }
            }
            else {
                break;
            }
        }
        
        return expr;
    }
    
    std::shared_ptr<Expression> parsePrimary() {
        // 数字
        if (peek().type == TokenType::NUMBER) {
            std::string value = advance().value;
            if (value.find('.') != std::string::npos) {
                return std::make_shared<LiteralExpr>(Value(std::stod(value)));
            } else {
                return std::make_shared<LiteralExpr>(Value(std::stoi(value)));
            }
        }
        
        // 字符串
        if (peek().type == TokenType::STRING) {
            return std::make_shared<LiteralExpr>(Value(advance().value));
        }
        
        // 标识符（变量）
        if (peek().type == TokenType::IDENTIFIER) {
            return std::make_shared<VarExpr>(advance().value);
        }
        
        // async调用
        if (peek().type == TokenType::s_ASYNC) {
            return parseAsync();
        }
        
        // 括号表达式
        if (match(TokenType::LPAREN)) {
            auto expr = parseExpression();
            expect(TokenType::RPAREN, ")");
            return expr;
        }
        
        // 数组字面量
        if (match(TokenType::LBRACKET)) {
            auto arrayExpr = std::make_shared<ArrayLiteralExpr>();
            
            if (peek().type != TokenType::RBRACKET) {
                arrayExpr->addElement(parseExpression());
                while (match(TokenType::COMMA)) {
                    arrayExpr->addElement(parseExpression());
                }
            }
            
            expect(TokenType::RBRACKET, "]");
            return arrayExpr;
        }

        // Map字面量
        if (match(TokenType::LBRACE)) {
            auto mapExpr = std::make_shared<MapLiteralExpr>();
            
            if (peek().type != TokenType::RBRACE) {
                // 解析第一个键值对
                auto key = parseExpression();
                expect(TokenType::COLON, ":");
                auto value = parseExpression();
                mapExpr->addEntry(key, value);
                
                // 解析后续键值对
                while (match(TokenType::COMMA)) {
                    // 允许尾随逗号
                    if (peek().type == TokenType::RBRACE) {
                        break;
                    }
                    key = parseExpression();
                    expect(TokenType::COLON, ":");
                    value = parseExpression();
                    mapExpr->addEntry(key, value);
                }
            }
            
            expect(TokenType::RBRACE, "}");
            return mapExpr;
        }

        // 环境操作表达式
        if (peek().type == TokenType::s_ENV_CREATE) {
            return parseEnvCreate();
        }
        if (peek().type == TokenType::s_ENV_DELETE) {
            return parseEnvDelete();
        }
        if (peek().type == TokenType::s_ENV_HAS) {
            return parseEnvHas();
        }
        if (peek().type == TokenType::s_ENV_LIST) {
            return parseEnvList();
        }
        if (peek().type == TokenType::s_ENV_SWITCH) {
            return parseEnvSwitch();
        }
        if (peek().type == TokenType::s_ENV_ADD_INT) {
            return parseEnvAddAttr("int");
        }
        if (peek().type == TokenType::s_ENV_ADD_DOUBLE) {
            return parseEnvAddAttr("double");
        }
        if (peek().type == TokenType::s_ENV_ADD_STR) {
            return parseEnvAddAttr("str");
        }
        if (peek().type == TokenType::s_ENV_HAS_ATTR) {
            return parseEnvHasAttr();
        }
        if (peek().type == TokenType::s_ENV_GET) {
            return parseEnvGetAttr("");
        }
        if (peek().type == TokenType::s_ENV_SET) {
            return parseEnvSetAttr("");
        }
        if (peek().type == TokenType::s_ENV_GET_INT) {
            return parseEnvGetAttr("int");
        }
        if (peek().type == TokenType::s_ENV_GET_DOUBLE) {
            return parseEnvGetAttr("double");
        }
        if (peek().type == TokenType::s_ENV_GET_STR) {
            return parseEnvGetAttr("str");
        }
        if (peek().type == TokenType::s_ENV_SET_INT) {
            return parseEnvSetAttr("int");
        }
        if (peek().type == TokenType::s_ENV_SET_DOUBLE) {
            return parseEnvSetAttr("double");
        }
        if (peek().type == TokenType::s_ENV_SET_STR) {
            return parseEnvSetAttr("str");
        }
        if (peek().type == TokenType::s_ENV_DEL_ATTR) {
            return parseEnvDelAttr();
        }
        if (peek().type == TokenType::s_ENV_LIST_ATTRS) {
            return parseEnvListAttrs();
        }
        if (peek().type == TokenType::s_ENV_GET_NAME) {
            return parseEnvGetName();
        }
        if (peek().type == TokenType::s_ENV_SET_NAME) {
            return parseEnvSetName();
        }
        if (peek().type == TokenType::s_ENV_GET_DESC) {
            return parseEnvGetDesc();
        }
        if (peek().type == TokenType::s_ENV_SET_DESC) {
            return parseEnvSetDesc();
        }
        if (peek().type == TokenType::s_ENV_GET_PATH) {
            return parseEnvGetPath();
        }
        if (peek().type == TokenType::s_ENV_SWITCH_PARENT) {
            return parseEnvSwitchParent();
        }
        if (peek().type == TokenType::s_ENV_SWITCH_PATH) {
            return parseEnvSwitchPath();
        }
        if (peek().type == TokenType::s_ENV_LIST_TREE) {
            return parseEnvListTree();
        }
        if (peek().type == TokenType::s_ENV_FIND) {
            return parseEnvFind();
        }
        
        throw std::runtime_error("Unexpected token: " + peek().value + " at line " + std::to_string(peek().line) + ". type: " + std::to_string(static_cast<int>(peek().type)));
    }
    
    std::shared_ptr<Expression> parseAsync() {
        advance(); // async
        expect(TokenType::LPAREN, "(");
        
        // 第一个参数是函数名（标识符）
        Token funcNameToken = expect(TokenType::IDENTIFIER, "function name");
        std::string funcName = funcNameToken.value;
        
        // 延迟到运行时从当前 Context 解析，支持实例级绑定并避免解析期全局污染。
        auto asyncExpr = std::make_shared<CallExpr>(funcName);
        
        // 解析参数
        while (match(TokenType::COMMA)) {
            asyncExpr->addArg(parseExpression());
        }
        
        expect(TokenType::RPAREN, ")");
        return asyncExpr;
    }
    
    // ==================== 语句解析 ====================

    std::shared_ptr<Statement> parseStatement() {
        const int startLine = peek().line;
        auto stmt = parseStatementInner();
        if (stmt && stmt->sourceLine == 0 && startLine > 0) {
            stmt->sourceLine = startLine;
        }
        return stmt;
    }

    std::shared_ptr<Statement> parseStatementInner() {
        // import语句
        if (peek().type == TokenType::s_IMPORT) {
            return parseImportStatement();
        }
        
        // let语句
        if (peek().type == TokenType::s_LET) {
            return parseLetStatement(true);
        }

        // 环境操作语句（新增）
        if (peek().type == TokenType::s_ENV_CREATE ||
            peek().type == TokenType::s_ENV_DELETE ||
            peek().type == TokenType::s_ENV_SWITCH ||
            peek().type == TokenType::s_ENV_ADD_INT ||
            peek().type == TokenType::s_ENV_ADD_DOUBLE ||
            peek().type == TokenType::s_ENV_ADD_STR ||
            peek().type == TokenType::s_ENV_SET_INT ||
            peek().type == TokenType::s_ENV_SET_DOUBLE ||
            peek().type == TokenType::s_ENV_SET_STR ||
            peek().type == TokenType::s_ENV_SET ||
            peek().type == TokenType::s_ENV_DEL_ATTR ||
            peek().type == TokenType::s_ENV_SET_NAME ||
            peek().type == TokenType::s_ENV_SET_DESC ||
            peek().type == TokenType::s_ENV_SWITCH_PARENT ||
            peek().type == TokenType::s_ENV_SWITCH_PATH) {
            // 这些可以作为语句独立使用
            auto expr = parseExpression();
            return std::make_shared<ExprStmt>(expr);
        }        
        
        // 赋值或函数调用或数组索引赋值
        if (peek().type == TokenType::IDENTIFIER) {
            // 使用更智能的前瞻检测
            return parseIdentifierStatement();
        }
        
        // if语句
        if (peek().type == TokenType::s_IF) {
            return parseIfStatement();
        }
        
        // while语句
        if (peek().type == TokenType::s_WHILE) {
            return parseWhileStatement();
        }
        
        // for语句
        if (peek().type == TokenType::s_FOR) {
            return parseForStatement();
        }
        
        // forin语句
        if (peek().type == TokenType::s_FORIN) {
            return parseForInStatement();
        }
        
        // switch语句
        if (peek().type == TokenType::s_SWITCH) {
            return parseSwitchStatement();
        }
        
        // func定义
        if (peek().type == TokenType::s_FUNC) {
            return parseFunctionDefinition();
        }
        
        // return语句
        if (peek().type == TokenType::s_RETURN) {
            return parseReturnStatement();
        }
        
        // yield语句
        if (peek().type == TokenType::s_YIELD) {
            return parseYieldStatement();
        }
        
        // break语句
        if (match(TokenType::s_BREAK)) {
            return std::make_shared<BreakStmt>();
        }
        
        // continue语句
        if (match(TokenType::s_CONTINUE)) {
            return std::make_shared<ContinueStmt>();
        }
        
        // print语句
        if (peek().type == TokenType::s_PRINT) {
            return parsePrintStatement();
        }
        
        throw std::runtime_error("Unexpected statement at line " + std::to_string(peek().line) + ": " + peek().value);
    }

    // 新增：智能解析标识符开头的语句
    std::shared_ptr<Statement> parseIdentifierStatement() {
        size_t savedPos = position;
        std::string identName = advance().value; // consume identifier
        
        // 检查下一个token
        TokenType nextType = peek().type;
        
        // 恢复位置
        position = savedPos;
        
        if (nextType == TokenType::EQUAL) {
            // 简单赋值: var = value
            return parseAssignment();
        } else if (nextType == TokenType::LBRACKET) {
            // 可能是数组索引赋值: arr[index] = value
            return parseIndexedAssignment();
        } else {
            // 表达式语句（函数调用等）
            auto expr = parseExpression();
            return std::make_shared<ExprStmt>(expr);
        }
    }

    // 解析简单赋值
    std::shared_ptr<Statement> parseAssignment() {
        Token varName = expect(TokenType::IDENTIFIER, "variable name");
        expect(TokenType::EQUAL, "=");
        auto expr = parseExpression();
        
        return std::make_shared<AssignStmt>(varName.value, expr);
    }

    // 解析索引赋值
    std::shared_ptr<Statement> parseIndexedAssignment() {
        Token baseName = expect(TokenType::IDENTIFIER, "variable name");
        
        // 收集所有索引
        std::vector<std::shared_ptr<Expression>> indices;
        while (match(TokenType::LBRACKET)) {
            indices.push_back(parseExpression());
            expect(TokenType::RBRACKET, "]");
        }
        
        // 必须有赋值
        expect(TokenType::EQUAL, "=");
        auto value = parseExpression();
        
        return std::make_shared<IndexedAssignStmt>(baseName.value, indices, value);
    }    

    // 在Parser类中添加
    std::shared_ptr<Statement> parseArrayIndexAssignment() {
        // arr[index] = value
        Token arrayName = expect(TokenType::IDENTIFIER, "array name");
        expect(TokenType::LBRACKET, "[");
        auto index = parseExpression();
        expect(TokenType::RBRACKET, "]");
        expect(TokenType::EQUAL, "=");
        auto value = parseExpression();
        
        return std::make_shared<ArrayIndexAssignStmt>(arrayName.value, index, value);
    }    

    std::shared_ptr<Statement> parseLetStatement(bool createNew) {
        if (createNew) {
            expect(TokenType::s_LET, "let");
        }
        
        Token varName = expect(TokenType::IDENTIFIER, "variable name");
        expect(TokenType::EQUAL, "=");
        auto expr = parseExpression();
        
        if (createNew) {
            return std::make_shared<LetStmt>(varName.value, expr);
        } else {
            // 不创建新变量，使用updateVariable
            return std::make_shared<AssignStmt>(varName.value, expr);
        }
    }
    
    std::shared_ptr<Statement> parseIfStatement() {
        expect(TokenType::s_IF, "if");
        auto condition = parseExpression();
        
        auto ifStmt = std::make_shared<IfStmt>(condition);
        
        // 解析then块
        while (peek().type != TokenType::s_ELSE && 
               peek().type != TokenType::s_END && 
               peek().type != TokenType::END_OF_FILE) {
            ifStmt->thenBlock->addStatement(parseStatement());
        }
        
        // 解析else块
        if (match(TokenType::s_ELSE)) {
            ifStmt->elseBlock = std::make_shared<BlockStmt>();
            while (peek().type != TokenType::s_END && peek().type != TokenType::END_OF_FILE) {
                ifStmt->elseBlock->addStatement(parseStatement());
            }
        }
        
        expect(TokenType::s_END, "end");
        return ifStmt;
    }
    
    std::shared_ptr<Statement> parseWhileStatement() {
        expect(TokenType::s_WHILE, "while");
        auto condition = parseExpression();
        
        auto whileStmt = std::make_shared<WhileStmt>(condition);
        
        while (peek().type != TokenType::s_END && peek().type != TokenType::END_OF_FILE) {
            whileStmt->body->addStatement(parseStatement());
        }
        
        expect(TokenType::s_END, "end");
        return whileStmt;
    }
    
    std::shared_ptr<Statement> parseForStatement() {
        expect(TokenType::s_FOR, "for");
        expect(TokenType::LPAREN, "(");
        
        // 解析初始化语句 (let i = 0)
        std::shared_ptr<Statement> init = nullptr;
        if (peek().type == TokenType::s_LET) {
            init = parseLetStatement(true);
        }
        expect(TokenType::COMMA, ",");
        
        // 解析条件表达式 (i < 10)
        auto condition = parseExpression();
        expect(TokenType::COMMA, ",");
        
        // 解析增量语句 (i = i + 1)
        std::shared_ptr<Statement> increment = nullptr;
        if (peek().type == TokenType::IDENTIFIER) {
            Token varName = advance();
            expect(TokenType::EQUAL, "=");
            auto expr = parseExpression();
            increment = std::make_shared<AssignStmt>(varName.value, expr);
        }
        
        expect(TokenType::RPAREN, ")");
        
        auto forStmt = std::make_shared<ForStmt>(init, condition, increment);
        
        // 解析循环体
        while (peek().type != TokenType::s_END && peek().type != TokenType::END_OF_FILE) {
            forStmt->body->addStatement(parseStatement());
        }
        
        expect(TokenType::s_END, "end");
        return forStmt;
    }
    
    std::shared_ptr<Statement> parseForInStatement() {
        expect(TokenType::s_FORIN, "forin");
        expect(TokenType::LPAREN, "(");
        
        // 解析循环变量名
        Token varToken = expect(TokenType::IDENTIFIER, "variable name");
        expect(TokenType::COMMA, ",");
        
        // 解析可迭代对象表达式
        auto iterable = parseExpression();
        
        expect(TokenType::RPAREN, ")");
        
        auto forinStmt = std::make_shared<ForInStmt>(varToken.value, iterable);
        
        // 解析循环体
        while (peek().type != TokenType::s_END && peek().type != TokenType::END_OF_FILE) {
            forinStmt->body->addStatement(parseStatement());
        }
        
        expect(TokenType::s_END, "end");
        return forinStmt;
    }
    
    std::shared_ptr<Statement> parseSwitchStatement() {
        expect(TokenType::s_SWITCH, "switch");
        expect(TokenType::LPAREN, "(");
        auto switchExpr = parseExpression();
        expect(TokenType::RPAREN, ")");
        
        auto switchStmt = std::make_shared<SwitchStmt>(switchExpr);
        
        while (peek().type == TokenType::s_CASE || peek().type == TokenType::s_DEFAULT) {
            if (peek().type == TokenType::s_CASE) {
                advance();
                auto caseExpr = parseExpression();
                auto caseBlock = std::make_shared<BlockStmt>();
                
                // 解析case块内容
                while (peek().type != TokenType::s_CASE && 
                       peek().type != TokenType::s_DEFAULT && 
                       peek().type != TokenType::s_END &&
                       peek().type != TokenType::END_OF_FILE) {
                    caseBlock->addStatement(parseStatement());
                }
                
                switchStmt->addCase(caseExpr, caseBlock);
            } else if (peek().type == TokenType::s_DEFAULT) {
                advance();
                auto defaultBlock = std::make_shared<BlockStmt>();
                
                while (peek().type != TokenType::s_END && peek().type != TokenType::END_OF_FILE) {
                    defaultBlock->addStatement(parseStatement());
                }
                
                switchStmt->setDefault(defaultBlock);
            }
        }
        
        expect(TokenType::s_END, "end");
        return switchStmt;
    }
    
    std::shared_ptr<Statement> parseFunctionDefinition() {
        expect(TokenType::s_FUNC, "func");
        Token funcName = expect(TokenType::IDENTIFIER, "function name");
        expect(TokenType::LPAREN, "(");
        
        auto func = std::make_shared<FunctionNode>(funcName.value);
        func->isGlobalMode = false;  // <<<< 添加这一行,强制函数模式
        
        // 解析参数
        if (peek().type != TokenType::RPAREN) {
            func->addParam(expect(TokenType::IDENTIFIER, "parameter").value);
            while (match(TokenType::COMMA)) {
                func->addParam(expect(TokenType::IDENTIFIER, "parameter").value);
            }
        }
        
        expect(TokenType::RPAREN, ")");
        
        try {
            // 解析函数体
            while (peek().type != TokenType::s_END && peek().type != TokenType::END_OF_FILE) {
                func->body->addStatement(parseStatement());
            }

        } catch (const std::runtime_error& e) {
            std::cerr << "Error parsing function '" << funcName.value << "': " << e.what() << std::endl;
            throw; // 重新抛出异常以便上层处理
        }        
        
        expect(TokenType::s_END, "end");
        return func;
    }
    
    std::shared_ptr<Statement> parseReturnStatement() {
        expect(TokenType::s_RETURN, "return");
        
        // 检查 return 后面是否有表达式
        // 如果后面是 end, else, 或者 EOF，说明是空 return
        std::shared_ptr<Expression> expr = nullptr;
        if (peek().type != TokenType::s_END && 
            peek().type != TokenType::s_ELSE && 
            peek().type != TokenType::END_OF_FILE) {
            expr = parseExpression();
        } else {
            // 空 return，返回 NONE 值
            expr = std::make_shared<LiteralExpr>(Value());
        }
        
        return std::make_shared<ReturnStmt>(expr);
    }
    
    std::shared_ptr<Statement> parseYieldStatement() {
        expect(TokenType::s_YIELD, "yield");
        auto expr = parseExpression();
        return std::make_shared<YieldStmt>(expr);
    }

    std::shared_ptr<Statement> parseImportStatement() {
        expect(TokenType::s_IMPORT, "import");
        Token pathToken = expect(TokenType::STRING, "file path");
        
        return std::make_shared<ImportStmt>(pathToken.value);
    }

    // 修改Parser::parsePrintStatement()
    std::shared_ptr<Statement> parsePrintStatement() {
        expect(TokenType::s_PRINT, "print");
        expect(TokenType::LPAREN, "(");
        
        // 尝试解析表达式
        auto expr = parseExpression();
        
        expect(TokenType::RPAREN, ")");
        
        return std::make_shared<PrintStmt>(expr);
    }

    // 环境操作解析方法声明（新增）
    std::shared_ptr<Expression> parseEnvCreate();
    std::shared_ptr<Expression> parseEnvDelete();
    std::shared_ptr<Expression> parseEnvHas();
    std::shared_ptr<Expression> parseEnvList();
    std::shared_ptr<Expression> parseEnvSwitch();
    std::shared_ptr<Expression> parseEnvAddAttr(const std::string& type);
    std::shared_ptr<Expression> parseEnvHasAttr();
    std::shared_ptr<Expression> parseEnvGetAttr(const std::string& type);
    std::shared_ptr<Expression> parseEnvSetAttr(const std::string& type);
    std::shared_ptr<Expression> parseEnvDelAttr();
    std::shared_ptr<Expression> parseEnvListAttrs();
    std::shared_ptr<Expression> parseEnvGetName();
    std::shared_ptr<Expression> parseEnvSetName();
    std::shared_ptr<Expression> parseEnvGetDesc();
    std::shared_ptr<Expression> parseEnvSetDesc();
    std::shared_ptr<Expression> parseEnvGetPath();
    std::shared_ptr<Expression> parseEnvSwitchParent();
    std::shared_ptr<Expression> parseEnvSwitchPath();
    std::shared_ptr<Expression> parseEnvListTree();
    std::shared_ptr<Expression> parseEnvFind();
    
public:
    Parser(const std::vector<Token>& toks) : tokens(toks) {}
    
    Parser(const std::vector<Token>& toks, const std::string& src) : tokens(toks), sourceCode(src) {
        // 分割源代码为行
        std::istringstream stream(sourceCode);
        std::string line;
        while (std::getline(stream, line)) {
            sourceLines.push_back(line);
        }
    }
    
    // 解析start函数
    std::shared_ptr<FunctionNode> parseStart() {
        expect(TokenType::s_START, "start");
        expect(TokenType::LPAREN, "(");
        
        auto startFunc = std::make_shared<FunctionNode>("__start__");
        startFunc->isGlobalMode = true; // 设置为全局模式
        
        // 解析参数
        if (peek().type != TokenType::RPAREN) {
            startFunc->addParam(expect(TokenType::IDENTIFIER, "parameter").value);
            while (match(TokenType::COMMA)) {
                startFunc->addParam(expect(TokenType::IDENTIFIER, "parameter").value);
            }
        }
        
        expect(TokenType::RPAREN, ")");
        
        // 解析函数体
        while (peek().type != TokenType::s_END && peek().type != TokenType::END_OF_FILE) {
            startFunc->body->addStatement(parseStatement());
        }
        
        expect(TokenType::s_END, "end");
        return startFunc;
    }
    
    // 解析多个语句（用于插入）
    std::vector<std::shared_ptr<Statement>> parseStatements() {
        std::vector<std::shared_ptr<Statement>> statements;
        
        while (peek().type != TokenType::END_OF_FILE) {
            statements.push_back(parseStatement());
        }
        
        return statements;
    }
    
};

// ==================== 脚本加载API ====================
class ScriptLoader {
public:
    // 处理 import 语句 - 递归加载导入的文件内容
    static std::string processImports(const std::string& script, const std::string& baseDir = "", 
                                      const std::string& sourceFile = "<string>", int startLineNumber = 1) {
        std::string result;
        std::istringstream iss(script);
        std::string line;
        int lineNumber = startLineNumber;
        
        while (std::getline(iss, line)) {
            // 简单的 import 检测（查找 import '...' 或 import "..."）
            size_t importPos = line.find("import");
            if (importPos != std::string::npos) {
                // 检查 import 前是否只有空白字符（避免匹配注释或字符串中的 import）
                bool isRealImport = true;
                for (size_t i = 0; i < importPos; ++i) {
                    if (line[i] != ' ' && line[i] != '\t') {
                        isRealImport = false;
                        break;
                    }
                }
                
                if (isRealImport) {
                    // 查找引号
                    size_t quote1 = line.find('\'', importPos);
                    size_t quote2 = line.find('\"', importPos);
                    size_t startQuote = (quote1 != std::string::npos && quote2 != std::string::npos) 
                        ? (std::min)(quote1, quote2) 
                        : (quote1 != std::string::npos ? quote1 : quote2);

                    try {
                        if (startQuote != std::string::npos) {
                            char quoteChar = line[startQuote];
                            size_t endQuote = line.find(quoteChar, startQuote + 1);
                            
                            if (endQuote != std::string::npos) {
                                std::string filePath = line.substr(startQuote + 1, endQuote - startQuote - 1);
                                
                                // 构建完整路径
                                std::string fullPath = filePath;
                                if (!baseDir.empty() && filePath[0] != '/' && filePath[0] != '\\' && (filePath.length() < 2 || filePath[1] != ':')) {
                                    // 处理相对路径
                                    fullPath = baseDir + "/" + filePath;
                                } else {
                                    // 当前进程根路径
                                    std::string nowEnvPath = std::filesystem::current_path().string();
                                    fullPath = nowEnvPath + "/" + filePath;
                                }
                                
                                // 读取文件内容
                                std::ifstream file(fullPath);
                                if (file.is_open()) {
                                    std::string importedContent((std::istreambuf_iterator<char>(file)), 
                                                            std::istreambuf_iterator<char>());
                                    file.close();
                                    
                                    // 递归处理导入文件中的 import
                                    size_t lastSlash = fullPath.find_last_of("/\\");
                                    std::string importBaseDir = (lastSlash != std::string::npos) 
                                        ? fullPath.substr(0, lastSlash) : baseDir;
                                    
                                    try {
                                        result += processImports(importedContent, importBaseDir, fullPath, 1);
                                        result += "\n";
                                        lineNumber++;
                                        continue;
                                    } catch (const std::exception& e) {
                                        // 传递嵌套导入的错误，添加调用链信息
                                        std::string errorMsg = std::string(e.what()) + 
                                            "\n  -> 从 " + sourceFile + ":" + std::to_string(lineNumber) + " 导入";
                                        throw std::runtime_error(errorMsg);
                                    }
                                } else {
                                    // 导入失败，抛出详细的错误信息
                                    std::string errorMsg = "import 错误: 无法打开文件 '" + fullPath + "'\n"
                                        "  位置: " + sourceFile + ":" + std::to_string(lineNumber) + "\n"
                                        "  原始导入: import '" + filePath + "'\n"
                                        "  基础目录: " + (baseDir.empty() ? "<当前目录>" : baseDir) + "\n"
                                        "  完整路径: " + fullPath;
                                    throw std::runtime_error(errorMsg);
                                }
                            } else {
                                // 引号不匹配
                                std::string errorMsg = "import 语法错误: 引号不匹配\n"
                                    "  位置: " + sourceFile + ":" + std::to_string(lineNumber) + "\n"
                                    "  内容: " + line;
                                throw std::runtime_error(errorMsg);
                            }
                        } else {
                            // 找不到引号
                            std::string errorMsg = "import 语法错误: 缺少引号\n"
                                "  位置: " + sourceFile + ":" + std::to_string(lineNumber) + "\n"
                                "  内容: " + line + "\n"
                                "  提示: import 语句格式应为 import 'filename' 或 import \"filename\"";
                            throw std::runtime_error(errorMsg);
                        }
                    } catch (const std::runtime_error& e) {
                        std::cerr << "导入错误: " << e.what() << std::endl;
                        throw; // 重新抛出异常以便上层处理
                    }                    
                }
            }
            result += line + "\n";
            lineNumber++;
        }
        
        return result;
    }
    
    // 从字符串加载脚本
    static std::pair<std::shared_ptr<FunctionNode>, std::shared_ptr<Context>> loadFromString(const std::string& script, IEnvironment* env = nullptr, const std::string& baseDir = "") {
        // 处理 import 语句
        std::string processedScript = processImports(script, baseDir, "<string>", 1);
        
        Lexer lexer(processedScript);
        auto tokens = lexer.tokenize();
        
        Parser parser(tokens, processedScript); // 传递源代码以便错误提示
        auto startFunc = parser.parseStart();
        
        // 创建独立的Context
        auto ctx = std::make_shared<Context>(env);
        ctx->inspector = std::make_shared<RuntimeInspector>(ctx.get(), nullptr, env);
        ctx->defineFunction(startFunc->name, startFunc);
        
        return {startFunc, ctx};
    }
    
    // 从文件加载脚本
    static std::pair<std::shared_ptr<FunctionNode>, std::shared_ptr<Context>> loadFromFile(const std::string& filename, IEnvironment* env = nullptr) {
        std::ifstream file(filename);
        if (!file.is_open()) {
            throw std::runtime_error("无法打开脚本文件: " + filename);
        }
        
        std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        file.close();
        
        // 获取文件所在目录作为 baseDir
        size_t lastSlash = filename.find_last_of("/\\");
        std::string baseDir = (lastSlash != std::string::npos) ? filename.substr(0, lastSlash) : "";
        
        // 处理 import 语句
        std::string processedScript = processImports(content, baseDir, filename, 1);
        
        Lexer lexer(processedScript);
        auto tokens = lexer.tokenize();
        
        Parser parser(tokens, processedScript); // 传递源代码以便错误提示
        auto startFunc = parser.parseStart();
        
        // 创建独立的Context
        auto ctx = std::make_shared<Context>(env);
        ctx->inspector = std::make_shared<RuntimeInspector>(ctx.get(), nullptr, env);
        ctx->defineFunction(startFunc->name, startFunc);
        
        return {startFunc, ctx};
    }
    
    // 解析语句片段（用于动态插入）
    static std::vector<std::shared_ptr<Statement>> parseStatements(const std::string& script) {
        Lexer lexer(script);
        auto tokens = lexer.tokenize();
        
        Parser parser(tokens, script); // 传递源代码以便错误提示
        return parser.parseStatements();
    }

    // 解析为可执行的函数（非start）
    static std::shared_ptr<FunctionNode> parseAsFunction(const std::string& script, const std::string& funcName = "__anonymous__") {
        // 将脚本包装成函数
        std::string wrappedScript = "func " + funcName + "()\n" + script + "\nend";
        
        Lexer lexer(wrappedScript);
        auto tokens = lexer.tokenize();
        
        Parser parser(tokens, wrappedScript); // 传递源代码以便错误提示
        auto statements = parser.parseStatements();
        
        if (!statements.empty()) {
            if (auto func = std::dynamic_pointer_cast<FunctionNode>(statements[0])) {
                return func;
            }
        }
        
        throw std::runtime_error("Failed to parse script as function");
    }

};

// ==================== 脚本对象封装 ====================
class Script {
public:
    std::shared_ptr<FunctionNode> startFunc;
    std::shared_ptr<Context> ctx;
    std::string name;
    std::string baseDir;  // 用于 import 解析的基础目录
    
    Script(const std::string& scriptName = "unnamed", IEnvironment* env = nullptr) : name(scriptName) {
        ctx = std::make_shared<Context>(env);
    }

    Script& attachEnvironment(IEnvironment* env);
    IEnvironment* environment() const;

    Script& bind(const std::string& functionName, HostCallback callback) {
        ctx->bindHost(functionName, std::move(callback));
        return *this;
    }

    Script& bindAsync(const std::string& functionName, AsyncCallback callback) {
        ctx->bindAsync(functionName, std::move(callback));
        return *this;
    }
    
    // 从字符串加载（可指定 baseDir 用于解析 import）
    void loadFromString(const std::string& script, const std::string& importBaseDir = "") {
        if (ctx->isSuspended()) throw std::runtime_error("Cannot reload a suspended script");
        auto loaded = ScriptLoader::loadFromString(script, environment(), importBaseDir);
        startFunc = loaded.first;
        baseDir = importBaseDir;
        // 保留现有变量、实例绑定和环境；只替换入口及脚本函数定义。
        ctx->defineFunction(startFunc->name, startFunc);
    }

    // 类型无关的简短别名，便于内嵌宿主使用。
    Script& load(const std::string& script, const std::string& importBaseDir = "") {
        loadFromString(script, importBaseDir);
        return *this;
    }
    
    // 从文件加载
    void loadFromFile(const std::string& filename) {
        if (ctx->isSuspended()) throw std::runtime_error("Cannot reload a suspended script");
        auto loaded = ScriptLoader::loadFromFile(filename, environment());
        startFunc = loaded.first;
        size_t lastSlash = filename.find_last_of("/\\");
        baseDir = (lastSlash != std::string::npos) ? filename.substr(0, lastSlash) : "";
        ctx->defineFunction(startFunc->name, startFunc);
    }
    
    Script& setSandboxLimits(uint64_t maxAstSteps,
                             int maxCallDepth = 24,
                             bool allowGlobal = false,
                             size_t maxStringBytes = 0,
                             size_t maxContainerElements = 0) {
        ctx->maxAstSteps = maxAstSteps;
        ctx->maxCallDepth = maxCallDepth;
        ctx->allowGlobalRegistry = allowGlobal;
        ctx->quietSandboxErrors = (maxAstSteps > 0 || !allowGlobal);
        ctx->maxStringBytes = maxStringBytes;
        ctx->maxContainerElements = maxContainerElements;
        return *this;
    }

    Script& resetStepBudget() {
        ctx->resetStepBudget();
        return *this;
    }

    // 执行脚本
    Value step_all(const std::vector<Value>& args = {}) {
        if (!startFunc) {
            throw std::runtime_error("No script loaded");
        }
        ctx->resetStepBudget();
        
        Value result;
        int iterations = 0;
        
        do {
            result = startFunc->step(*ctx, args);
            if (++iterations > 1000) {
                throw std::runtime_error("Script execution timeout: " + name);
            }
        } while (ctx->isSuspended());
        
        return result;
    }

    Value run(const std::vector<Value>& args = {}) { return step_all(args); }
    Value run(std::initializer_list<Value> args) { return step_all(std::vector<Value>(args)); }

    // 单步执行（支持挂起）
    Value step(const std::vector<Value>& args = {}) {
        if (!startFunc) {
            throw std::runtime_error("No script loaded");
        }
        
        return startFunc->step(*ctx, args);
    }
    
    // 获取变量
    Value getVariable(const std::string& name) {
        return ctx->getVariable(name);
    }
    
    // 设置变量
    void setVariable(const std::string& name, const Value& value) {
        ctx->setVariable(name, value);
    }
    
    // 检查是否挂起
    bool isSuspended() const {
        return ctx->isSuspended();
    }
    
    // 获取Context
    Context* getContext() {
        return ctx.get();
    }
};

// ==================== 语法树导出器 ====================
class ScriptExporter {
private:
    std::ostringstream output;
    int indentLevel = 0;
    
    void indent() {
        for (int i = 0; i < indentLevel; ++i) {
            output << "    ";
        }
    }
    
    void writeLine(const std::string& line) {
        indent();
        output << line << "\n";
    }
    
    std::string escapeString(const std::string& str) {
        std::string result;
        for (char c : str) {
            switch (c) {
                case '\n': result += "\\n"; break;
                case '\t': result += "\\t"; break;
                case '\r': result += "\\r"; break;
                case '\\': result += "\\\\"; break;
                case '\"': result += "\\\""; break;
                default: result += c; break;
            }
        }
        return result;
    }
    
    void exportValue(const Value& v) {
        switch (v.type) {
            case Value::Type::INT:
                output << v.asInt64();
                break;
            case Value::Type::DOUBLE:
                output << v.asDouble();
                break;
            case Value::Type::STRING:
                output << "\"" << escapeString(v.string()) << "\"";
                break;
            case Value::Type::ARRAY:
                output << "[";
                for (size_t i = 0; i < v.array().size(); ++i) {
                    if (i > 0) output << ", ";
                    exportValue(v.array()[i]);
                }
                output << "]";
                break;
            case Value::Type::MAP: {
                    output << "{";
                    bool first = true;
                    for (const auto& pair : v.map()) {
                        if (!first) output << ", ";
                        output << pair.first << ": ";
                        exportValue(pair.second);
                        first = false;
                    }
                    output << "}";
                }
                break;
            default:
                output << "null";
                break;
        }
    }
    
    // 导出环境相关的表达式
    bool exportEnvExpression(const std::shared_ptr<Expression>& expr);
    
    void exportExpression(const std::shared_ptr<Expression>& expr) {
        if (auto lit = std::dynamic_pointer_cast<LiteralExpr>(expr)) {
            exportValue(lit->value);
        } else if (auto var = std::dynamic_pointer_cast<VarExpr>(expr)) {
            output << var->name;
        } else if (auto bin = std::dynamic_pointer_cast<BinaryExpr>(expr)) {
            exportExpression(bin->left);
            output << " " << bin->op << " ";
            exportExpression(bin->right);
        } else if (auto call = std::dynamic_pointer_cast<CallExpr>(expr)) {
            output << call->funcName << "(";
            for (size_t i = 0; i < call->args.size(); ++i) {
                if (i > 0) output << ", ";
                exportExpression(call->args[i]);
            }
            output << ")";
        } else if (auto arrAccess = std::dynamic_pointer_cast<ArrayAccessExpr>(expr)) {
            exportExpression(arrAccess->array);
            output << "[";
            exportExpression(arrAccess->index);
            output << "]";
        } else if (auto arrLit = std::dynamic_pointer_cast<ArrayLiteralExpr>(expr)) {
            output << "[";
            for (size_t i = 0; i < arrLit->elements.size(); ++i) {
                if (i > 0) output << ", ";
                exportExpression(arrLit->elements[i]);
            }
            output << "]";
        } else if (auto asyncCall = std::dynamic_pointer_cast<AsyncCallExpr>(expr)) {
            output << "async(";
            // 需要保存async函数名的映射
            output << "unknownAsyncFunc";
            for (size_t i = 0; i < asyncCall->args.size(); ++i) {
                output << ", ";
                exportExpression(asyncCall->args[i]);
            }
            output << ")";
        } else if (exportEnvExpression(expr)) {
            // 已处理环境表达式
        } else {
            output << "/* unknown expression */";
        }
    }
    
    void exportStatement(const std::shared_ptr<Node>& stmt) {
        if (auto letStmt = std::dynamic_pointer_cast<LetStmt>(stmt)) {
            indent();
            output << "let " << letStmt->varName << " = ";
            exportExpression(letStmt->expr);
            output << "\n";
        } else if (auto assignStmt = std::dynamic_pointer_cast<AssignStmt>(stmt)) {
            indent();
            output << assignStmt->varName << " = ";
            exportExpression(assignStmt->expr);
            output << "\n";
        } else if (auto indexAssign = std::dynamic_pointer_cast<IndexedAssignStmt>(stmt)) {
            indent();
            output << indexAssign->baseName;
            for (auto& idx : indexAssign->indices) {
                output << "[";
                exportExpression(idx);
                output << "]";
            }
            output << " = ";
            exportExpression(indexAssign->value);
            output << "\n";
        } else if (auto ifStmt = std::dynamic_pointer_cast<IfStmt>(stmt)) {
            indent();
            output << "if ";
            exportExpression(ifStmt->condition);
            output << "\n";
            indentLevel++;
            exportBlock(ifStmt->thenBlock);
            indentLevel--;
            
            if (ifStmt->elseBlock && !ifStmt->elseBlock->statements.empty()) {
                writeLine("else");
                indentLevel++;
                exportBlock(ifStmt->elseBlock);
                indentLevel--;
            }
            
            writeLine("end");
        } else if (auto whileStmt = std::dynamic_pointer_cast<WhileStmt>(stmt)) {
            indent();
            output << "while ";
            exportExpression(whileStmt->condition);
            output << "\n";
            indentLevel++;
            exportBlock(whileStmt->body);
            indentLevel--;
            writeLine("end");
        } else if (auto switchStmt = std::dynamic_pointer_cast<SwitchStmt>(stmt)) {
            indent();
            output << "switch(";
            exportExpression(switchStmt->switchExpr);
            output << ")\n";
            
            indentLevel++;
            for (auto& caseItem : switchStmt->cases) {
                indent();
                output << "case ";
                exportExpression(caseItem.first);
                output << "\n";
                indentLevel++;
                exportBlock(caseItem.second);
                indentLevel--;
            }
            
            if (switchStmt->defaultBlock) {
                writeLine("default");
                indentLevel++;
                exportBlock(switchStmt->defaultBlock);
                indentLevel--;
            }
            indentLevel--;
            
            writeLine("end");
        } else if (auto funcNode = std::dynamic_pointer_cast<FunctionNode>(stmt)) {
            indent();
            output << "func " << funcNode->name << "(";
            for (size_t i = 0; i < funcNode->params.size(); ++i) {
                if (i > 0) output << ", ";
                output << funcNode->params[i];
            }
            output << ")\n";
            
            indentLevel++;
            exportBlock(funcNode->body);
            indentLevel--;
            writeLine("end");
        } else if (auto retStmt = std::dynamic_pointer_cast<ReturnStmt>(stmt)) {
            indent();
            output << "return ";
            exportExpression(retStmt->expr);
            output << "\n";
        } else if (auto breakStmt = std::dynamic_pointer_cast<BreakStmt>(stmt)) {
            writeLine("break");
        } else if (auto continueStmt = std::dynamic_pointer_cast<ContinueStmt>(stmt)) {
            writeLine("continue");
        } else if (auto importStmt = std::dynamic_pointer_cast<ImportStmt>(stmt)) {
            indent();
            output << "import '" << importStmt->filePath << "'\n";
        } else if (auto printStmt = std::dynamic_pointer_cast<PrintStmt>(stmt)) {
            indent();
            output << "print(";
            if (printStmt->isExpression) {
                exportExpression(printStmt->expr);
            } else {
                output << printStmt->varName;
            }
            output << ")\n";
        } else if (auto exprStmt = std::dynamic_pointer_cast<ExprStmt>(stmt)) {
            indent();
            exportExpression(exprStmt->expr);
            output << "\n";
        } else {
            writeLine("/* unknown statement */");
        }
    }
    
    void exportBlock(const std::shared_ptr<BlockStmt>& block) {
        if (!block) return;
        for (auto& stmt : block->statements) {
            exportStatement(stmt);
        }
    }
    
public:
    // 导出Script对象
    std::string exportScript(const Script& script) {
        output.str("");
        output.clear();
        
        if (!script.startFunc) {
            return "// Empty script\n";
        }
        
        // 导出start函数
        output << "start(";
        for (size_t i = 0; i < script.startFunc->params.size(); ++i) {
            if (i > 0) output << ", ";
            output << script.startFunc->params[i];
        }
        output << ")\n";
        
        indentLevel++;
        exportBlock(script.startFunc->body);
        indentLevel--;
        
        output << "end\n";
        
        return output.str();
    }
    
    // 导出ScriptBuilder（C++宏方式）
    std::string exportBuilder(const ScriptBuilder& builder) {
        output.str("");
        output.clear();
        
        output << "start()\n";
        indentLevel++;
        exportBlock(builder.root);
        indentLevel--;
        output << "end\n";
        
        return output.str();
    }
    
    // 保存到文件
    static void saveToFile(const std::string& content, const std::string& filename) {
        std::ofstream file(filename);
        if (!file.is_open()) {
            throw std::runtime_error("Cannot open file for writing: " + filename);
        }
        file << content;
        file.close();
    }
};

// ==================== 脚本管理器（支持多脚本并行）====================
class ScriptManager {
private:
    std::map<std::string, std::shared_ptr<Script>> scripts;
    
public:
    // 创建新脚本
    std::shared_ptr<Script> createScript(const std::string& name) {
        auto script = std::make_shared<Script>(name);
        scripts[name] = script;
        return script;
    }
    
    // 加载脚本
    std::shared_ptr<Script> loadScript(const std::string& name, const std::string& source) {
        auto script = createScript(name);
        script->loadFromString(source);
        return script;
    }
    
    // 加载脚本文件
    std::shared_ptr<Script> loadScriptFile(const std::string& name, const std::string& filename) {
        auto script = createScript(name);
        script->loadFromFile(filename);
        return script;
    }
    
    // 获取脚本
    std::shared_ptr<Script> getScript(const std::string& name) {
        auto it = scripts.find(name);
        if (it != scripts.end()) {
            return it->second;
        }
        return nullptr;
    }
    
    // 删除脚本
    void removeScript(const std::string& name) {
        scripts.erase(name);
    }
    
    // 执行所有脚本一次（轮询）
    void stepAll() {
        for (auto& pair : scripts) {
            if (pair.second->isSuspended()) {
                pair.second->step();
            }
        }
    }
    
    // 列出所有脚本
    std::vector<std::string> listScripts() const {
        std::vector<std::string> names;
        for (const auto& pair : scripts) {
            names.push_back(pair.first);
        }
        return names;
    }
};

// 全局脚本管理器
static ScriptManager g_scriptManager;

// ==================== 运行时检查器（问题3） ====================

class RuntimeInspector {
public:
    Context* ctx;
    ScriptBuilder* builder;
    IEnvironment* environment; // 当前会话的通用宿主环境
    
    RuntimeInspector(Context* c, ScriptBuilder* b, IEnvironment* env = nullptr) 
        : ctx(c), builder(b), environment(env) {
        if (!builder && NL::g_builder) {
            this->builder = NL::g_builder;
        }
    }
    
    // ==================== 变量操作 ====================
    Value getVar(const std::string& name) {
        return ctx->getVariable(name);
    }
    
    void setVar(const std::string& name, const Value& value) {
        ctx->updateVariable(name, value);
    }
    
    bool hasVar(const std::string& name) {
        return ctx->hasVariable(name);
    }
    
    void deleteVar(const std::string& name) {
        for (auto it = ctx->scopes.rbegin(); it != ctx->scopes.rend(); ++it) {
            if (it->find(name) != it->end()) {
                it->erase(name);
                return;
            }
        }
    }
    
    // ==================== 作用域操作 ====================
    size_t getScopeDepth() const {
        return ctx->scopes.size();
    }
    
    std::vector<std::string> getScopeVariables(size_t depth = 0) const {
        std::vector<std::string> vars;
        if (depth >= ctx->scopes.size()) return vars;
        
        const auto& scope = ctx->scopes[ctx->scopes.size() - 1 - depth];
        for (const auto& pair : scope) {
            vars.push_back(pair.first);
        }
        return vars;
    }
    
    // ==================== 函数操作 ====================
    bool hasFunction(const std::string& name) {
        return ctx->hasFunction(name);
    }
    
    std::vector<std::string> getFunctions() const {
        std::vector<std::string> funcs;
        for (const auto& pair : ctx->functions) {
            funcs.push_back(pair.first);
        }
        return funcs;
    }
    
    // ==================== 语句操作（修复）====================
    
    // 添加语句到当前块
    void addStatement(std::shared_ptr<Node> stmt) {
        if (builder && !builder->blockStack.empty()) {
            builder->blockStack.back()->addStatement(stmt);
        }
    }
    
    // 重载：添加表达式语句并返回表达式（用于 ASYNC 宏）
    std::shared_ptr<Expression> addStatement(std::shared_ptr<ExprStmt> exprStmt) {
        if (builder && !builder->blockStack.empty()) {
            builder->blockStack.back()->addStatement(exprStmt);
        }
        return exprStmt->expr;
    }
    
    // 追加语句（修复：添加缺失的函数）
    void appendStatement(std::shared_ptr<Node> stmt) {
        addStatement(stmt); // 实际上就是addStatement
    }
    
    // 添加IF语句
    std::shared_ptr<IfStmt> addIf(std::shared_ptr<Expression> condition) {
        auto ifStmt = std::make_shared<IfStmt>(condition);
        addStatement(ifStmt);
        return ifStmt;
    }
    
    // 添加WHILE循环
    std::shared_ptr<WhileStmt> addWhile(std::shared_ptr<Expression> condition) {
        auto whileStmt = std::make_shared<WhileStmt>(condition);
        addStatement(whileStmt);
        return whileStmt;
    }
    
    // 添加FOR循环
    std::shared_ptr<ForStmt> addFor(std::shared_ptr<Statement> init,
                                     std::shared_ptr<Expression> condition,
                                     std::shared_ptr<Statement> increment) {
        auto forStmt = std::make_shared<ForStmt>(init, condition, increment);
        addStatement(forStmt);
        return forStmt;
    }
    
    // 添加函数定义
    std::shared_ptr<FunctionNode> addFunction(const std::string& name,
                                               const std::vector<std::string>& params) {
        auto func = std::make_shared<FunctionNode>(name);
        for (const auto& param : params) {
            func->addParam(param);
        }
        
        addStatement(func);
        ctx->defineFunction(name, func);
        return func;
    }
    
    // 添加变量赋值语句
    void addLet(const std::string& varName, std::shared_ptr<Expression> expr) {
        auto letStmt = std::make_shared<LetStmt>(varName, expr);
        addStatement(letStmt);
    }
    
    // 添加表达式语句
    void addExprStmt(std::shared_ptr<Expression> expr) {
        auto exprStmt = std::make_shared<ExprStmt>(expr);
        addStatement(exprStmt);
    }
    
    // ==================== 语法树查询 ====================
    
    size_t getCurrentBlockSize() const {
        if (builder && !builder->blockStack.empty()) {
            return builder->blockStack.back()->statements.size();
        }
        return 0;
    }
    
    std::shared_ptr<Node> getStatementAt(size_t index) {
        if (builder && !builder->blockStack.empty()) {
            auto& stmts = builder->blockStack.back()->statements;
            if (index < stmts.size()) {
                return stmts[index];
            }
        }
        return nullptr;
    }
    
    bool deleteStatementAt(size_t index) {
        if (builder && !builder->blockStack.empty()) {
            auto& block = builder->blockStack.back();
            auto& stmts = block->statements;
            
            if (index < stmts.size()) {
                if (index <= ctx->getInsideScops()->insideIndex) {
                    ctx->getInsideScops()->insideIndex--;
                }
                stmts.erase(stmts.begin() + index);
                return true;
            }
        }
        return false;
    }
    
    bool insertStatementAt(size_t index, std::shared_ptr<Node> stmt) {
        if (builder && !builder->blockStack.empty()) {
            auto& block = builder->blockStack.back();
            auto& stmts = block->statements;
            
            if (index <= stmts.size()) {
                if (index <= ctx->getInsideScops()->insideIndex) {
                    ctx->getInsideScops()->insideIndex++;
                }
                stmts.insert(stmts.begin() + index, stmt);
                return true;
            }
        }
        return false;
    }
    
    // 安全的插入语句
    bool insertStatementSafe(size_t index, std::shared_ptr<Node> stmt) {
        return insertStatementAt(index, stmt);
    }
    
    // 安全的删除语句
    bool deleteStatementSafe(size_t index) {
        return deleteStatementAt(index);
    }
    
    void clearCurrentBlock() {
        if (builder && !builder->blockStack.empty()) {
            builder->blockStack.back()->statements.clear();
        }
    }
    
    size_t getBlockStackDepth() const {
        if (builder) {
            return builder->blockStack.size();
        }
        return 0;
    }
    
    // ==================== 表达式构建辅助 ====================
    
    std::shared_ptr<Expression> makeLiteral(const Value& v) {
        return std::make_shared<LiteralExpr>(v);
    }
    
    std::shared_ptr<Expression> makeVar(const std::string& name) {
        return std::make_shared<VarExpr>(name);
    }
    
    std::shared_ptr<Expression> makeBinary(std::shared_ptr<Expression> left,
                                            const std::string& op,
                                            std::shared_ptr<Expression> right) {
        return std::make_shared<BinaryExpr>(left, op, right);
    }
    
    std::shared_ptr<Expression> makeCall(const std::string& funcName,
                                          const std::vector<std::shared_ptr<Expression>>& args) {
        auto callExpr = std::make_shared<CallExpr>(funcName);
        for (auto& arg : args) {
            callExpr->addArg(arg);
        }
        return callExpr;
    }
    
    // ==================== 旧版脚本加载接口（修复兼容性）====================
    
    // 加载并执行脚本（修复）
    Value loadAndExecuteScript(const std::string& script, const std::vector<Value>& args = {}) {
        auto [startFunc, scriptCtx] = ScriptLoader::loadFromString(script);
        
        // 在当前Context中定义并执行
        ctx->defineFunction(startFunc->name, startFunc);
        
        // 执行直到完成
        Value result;
        int iterations = 0;
        do {
            result = startFunc->step(*ctx, args);
            if (++iterations > 1000) {
                throw std::runtime_error("Script execution timeout");
            }
        } while (ctx->isSuspended());
        
        return result;
    }
    
    // 从文件加载并执行（修复）
    Value loadAndExecuteFile(const std::string& filename, const std::vector<Value>& args = {}) {
        auto [startFunc, scriptCtx] = ScriptLoader::loadFromFile(filename);
        
        ctx->defineFunction(startFunc->name, startFunc);
        
        Value result;
        int iterations = 0;
        do {
            result = startFunc->step(*ctx, args);
            if (++iterations > 1000) {
                throw std::runtime_error("Script execution timeout");
            }
        } while (ctx->isSuspended());
        
        return result;
    }
    
    // 解析并插入语句到当前位置（旧版）
    void insertScriptStatements(const std::string& script, size_t position = SIZE_MAX) {
        auto statements = ScriptLoader::parseStatements(script);
        
        if (builder && !builder->blockStack.empty()) {
            auto& blockStmts = builder->blockStack.back()->statements;
            
            if (position == SIZE_MAX || position > blockStmts.size()) {
                for (auto& stmt : statements) {
                    blockStmts.push_back(stmt);
                }
            } else {
                blockStmts.insert(blockStmts.begin() + position, 
                                 statements.begin(), statements.end());
            }
        }
    }
    
    // ==================== 新版子脚本API ====================
    
    // 从字符串创建子脚本
    std::shared_ptr<Script> createSubScript(const std::string& source) {
        auto script = std::make_shared<Script>();
        script->loadFromString(source);
        return script;
    }
    
    // 执行子脚本
    Value step_all(std::shared_ptr<Script> script, const std::vector<Value>& args = {}) {
        return script->step_all(args);
    }
    
    // 将子脚本作为函数挂接到当前语法树
    void attachSubScriptAsFunction(std::shared_ptr<Script> script, 
                                    const std::string& funcName) {
        if (script->startFunc) {
            auto funcCopy = std::make_shared<FunctionNode>(funcName);
            funcCopy->body = script->startFunc->body;
            funcCopy->params = script->startFunc->params;
            funcCopy->isGlobalMode = false;
            
            ctx->defineFunction(funcName, funcCopy);
        }
    }
    
    // 将子脚本的语句插入到当前位置（修复）
    void inlineSubScript(std::shared_ptr<Script> script) {
        if (script->startFunc && script->startFunc->body) {
            for (auto& stmt : script->startFunc->body->statements) {
                appendStatement(stmt);
            }
        }
    }
    
    // ==================== 便捷API ====================
    
    // ==================== 子脚本便捷API ====================
    
    // 方式1：使用C++宏创建子脚本
    template<typename Func>
    std::shared_ptr<Script> createSubScriptMacro(Func buildFunc) {
        auto script = std::make_shared<Script>();
        auto prevBuilder = g_builder;
        
        g_builder = new ScriptBuilder();
        buildFunc(); // 执行宏构建
        
        auto startFunc = std::make_shared<FunctionNode>("__start__");
        startFunc->isGlobalMode = true;
        startFunc->body = g_builder->root;
        
        script->startFunc = startFunc;
        script->ctx->defineFunction(startFunc->name, startFunc);
        
        delete g_builder;
        g_builder = prevBuilder;
        
        return script;
    }
    
    // 直接执行脚本并获取返回值
    Value evalScript(const std::string& source, const std::vector<Value>& args = {}) {
        auto script = createSubScript(source);
        return step_all(script, args);
    }
    
    // 内联脚本到当前位置
    void inlineScript(const std::string& source) {
        auto script = createSubScript(source);
        inlineSubScript(script);
    }
    
    // 定义脚本函数
    void defineScriptFunction(const std::string& funcName, const std::string& source) {
        auto script = createSubScript(source);
        attachSubScriptAsFunction(script, funcName);
    }
    
    // ==================== 脚本导出API ====================
    
    // 导出当前语法树为脚本字符串
    std::string exportCurrentScript() {
        if (!builder) {
            throw std::runtime_error("No builder available");
        }
        
        ScriptExporter exporter;
        return exporter.exportBuilder(*builder);
    }
    
    // 导出当前语法树到文件
    void exportCurrentScriptToFile(const std::string& filename) {
        std::string content = exportCurrentScript();
        ScriptExporter::saveToFile(content, filename);
    }
    
    // 导出Script对象为字符串
    std::string exportScript(const Script& script) {
        ScriptExporter exporter;
        return exporter.exportScript(script);
    }
    
    // 导出Script对象到文件
    void exportScriptToFile(const Script& script, const std::string& filename) {
        std::string content = exportScript(script);
        ScriptExporter::saveToFile(content, filename);
    }    
    
    // ==================== 调试输出 ====================
    
    void dumpState() const {
        ctx->printScopes();
        std::cout << "Functions: ";
        for (const auto& pair : ctx->functions) {
            std::cout << pair.first << " ";
        }
        std::cout << std::endl;
    }
    
    void dumpCurrentBlock() const {
        if (builder && !builder->blockStack.empty()) {
            std::cout << "=== Current Block ===" << std::endl;
            std::cout << "Statement count: " << builder->blockStack.back()->statements.size() << std::endl;
            std::cout << "Block stack depth: " << builder->blockStack.size() << std::endl;
        }
    }
};

// Script 环境访问需要在 RuntimeInspector 完整定义之后实现。
inline Script& Script::attachEnvironment(IEnvironment* env) {
    ctx->inspector->environment = env;
    return *this;
}

inline IEnvironment* Script::environment() const {
    return ctx->inspector->environment;
}

// ==================== SmartExprWrapper 实现 ====================
// 转换运算符的实现（需要在 ExprWrapper 定义之后）
inline SmartExprWrapper::operator ExprWrapper() const {
    used = true;
    return ExprWrapper(expr);
}

} // namespace NL

