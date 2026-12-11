#pragma once
/*
 * NLSay Environment 运行时表达式节点
 * 提供在脚本运行时执行的环境操作表达式
 */

#include "NLSay.h"

// 前向声明(全局命名空间)
class Environment;

namespace NL {

// ==================== 环境操作表达式基类 ====================
class EnvironmentOpExpr : public Expression {
protected:
    IEnvironment* getEnv(Context& ctx) const;
};

// ==================== 子环境操作表达式 ====================

// 创建子环境表达式
class EnvCreateExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    std::shared_ptr<Expression> descExpr;
    
    EnvCreateExpr(std::shared_ptr<Expression> name, std::shared_ptr<Expression> desc)
        : nameExpr(name), descExpr(desc) {}
    
    Value eval(Context& ctx) override;
};

// 删除子环境表达式
class EnvDeleteExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    
    EnvDeleteExpr(std::shared_ptr<Expression> name)
        : nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// 检查子环境存在表达式
class EnvHasExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    
    EnvHasExpr(std::shared_ptr<Expression> name)
        : nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// 列出所有子环境表达式
class EnvListExpr : public EnvironmentOpExpr {
public:
    Value eval(Context& ctx) override;
};

// 获取子环境表达式（返回环境指针）
class EnvGetExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    
    EnvGetExpr(std::shared_ptr<Expression> name)
        : nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// ==================== 环境变量操作表达式 ====================

// 添加环境变量表达式
class EnvAddAttrExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    std::shared_ptr<Expression> valueExpr;
    std::shared_ptr<Expression> descExpr;
    std::string typeName; // "int", "double", "str"
    
    EnvAddAttrExpr(const std::string& type, 
                   std::shared_ptr<Expression> name,
                   std::shared_ptr<Expression> value,
                   std::shared_ptr<Expression> desc)
        : typeName(type), nameExpr(name), valueExpr(value), descExpr(desc) {}
    
    Value eval(Context& ctx) override;
};

// 检查环境变量存在表达式
class EnvHasAttrExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    
    EnvHasAttrExpr(std::shared_ptr<Expression> name)
        : nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// 获取环境变量表达式
class EnvGetAttrExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    std::string typeName; // "int", "double", "str"
    
    EnvGetAttrExpr(const std::string& type, std::shared_ptr<Expression> name)
        : typeName(type), nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// 设置环境变量表达式
class EnvSetAttrExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    std::shared_ptr<Expression> valueExpr;
    std::string typeName; // "int", "double", "str"
    
    EnvSetAttrExpr(const std::string& type,
                   std::shared_ptr<Expression> name,
                   std::shared_ptr<Expression> value)
        : typeName(type), nameExpr(name), valueExpr(value) {}
    
    Value eval(Context& ctx) override;
};

// 删除环境变量表达式
class EnvDelAttrExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    
    EnvDelAttrExpr(std::shared_ptr<Expression> name)
        : nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// 列出所有环境变量表达式
class EnvListAttrsExpr : public EnvironmentOpExpr {
public:
    Value eval(Context& ctx) override;
};

// 切换当前环境表达式
class EnvSwitchExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    
    EnvSwitchExpr(std::shared_ptr<Expression> name)
        : nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// ==================== 环境属性和导航表达式 ====================

// 获取当前环境名称表达式
class EnvGetNameExpr : public EnvironmentOpExpr {
public:
    EnvGetNameExpr() = default;
    Value eval(Context& ctx) override;
};

// 设置当前环境名称表达式
class EnvSetNameExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> nameExpr;
    
    EnvSetNameExpr(std::shared_ptr<Expression> name)
        : nameExpr(name) {}
    
    Value eval(Context& ctx) override;
};

// 获取当前环境描述表达式
class EnvGetDescExpr : public EnvironmentOpExpr {
public:
    EnvGetDescExpr() = default;
    Value eval(Context& ctx) override;
};

// 获取当前环境绝对路径表达式
class EnvGetPathExpr : public EnvironmentOpExpr {
public:
    EnvGetPathExpr() = default;
    Value eval(Context& ctx) override;
};

// 设置当前环境描述表达式
class EnvSetDescExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> descExpr;
    
    EnvSetDescExpr(std::shared_ptr<Expression> desc)
        : descExpr(desc) {}
    
    Value eval(Context& ctx) override;
};

// 切换到父环境表达式
class EnvSwitchParentExpr : public EnvironmentOpExpr {
public:
    str pathExpr;
    EnvSwitchParentExpr(const str& path)
        : pathExpr(path) {}

    Value eval(Context& ctx) override;
};

// 路径切换环境表达式（支持绝对和相对路径）
class EnvSwitchPathExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> pathExpr;
    
    EnvSwitchPathExpr(std::shared_ptr<Expression> path)
        : pathExpr(path) {}
    
    Value eval(Context& ctx) override;
};

// 列出环境树表达式（返回所有子环境的绝对路径）
class EnvListTreeExpr : public EnvironmentOpExpr {
public:
    str pathExpr;
    EnvListTreeExpr(const str& path)
        : pathExpr(path) {}
    Value eval(Context& ctx) override;
};

// 模式查找环境表达式（返回匹配模式的所有环境路径）
class EnvFindExpr : public EnvironmentOpExpr {
public:
    std::shared_ptr<Expression> patternExpr;
    
    EnvFindExpr(std::shared_ptr<Expression> pattern)
        : patternExpr(pattern) {}
    
    Value eval(Context& ctx) override;
};

} // namespace NL
