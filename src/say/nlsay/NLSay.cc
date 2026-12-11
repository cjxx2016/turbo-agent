#pragma once

#include "NLSay.h"
#include "NLSayEnvExpr.h"

namespace NL {

// 环境操作解析实现
std::shared_ptr<Expression> Parser::parseEnvCreate() {
    advance(); // env_create
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::COMMA, ",");
    auto desc = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvCreateExpr>(name, desc);
}

std::shared_ptr<Expression> Parser::parseEnvDelete() {
    advance(); // env_delete
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvDeleteExpr>(name);
}

std::shared_ptr<Expression> Parser::parseEnvHas() {
    advance(); // env_has
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvHasExpr>(name);
}

std::shared_ptr<Expression> Parser::parseEnvList() {
    advance(); // env_list
    expect(TokenType::LPAREN, "(");
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvListExpr>();
}

std::shared_ptr<Expression> Parser::parseEnvSwitch() {
    advance(); // env_switch
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvSwitchExpr>(name);
}

std::shared_ptr<Expression> Parser::parseEnvAddAttr(const std::string& type) {
    advance(); // env_add_*
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::COMMA, ",");
    auto value = parseExpression();
    expect(TokenType::COMMA, ",");
    auto desc = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvAddAttrExpr>(type, name, value, desc);
}

std::shared_ptr<Expression> Parser::parseEnvHasAttr() {
    advance(); // env_has_attr
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvHasAttrExpr>(name);
}

std::shared_ptr<Expression> Parser::parseEnvGetAttr(const std::string& type) {
    advance(); // env_get_*
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvGetAttrExpr>(type, name);
}

std::shared_ptr<Expression> Parser::parseEnvSetAttr(const std::string& type) {
    advance(); // env_set_*
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::COMMA, ",");
    auto value = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvSetAttrExpr>(type, name, value);
}

std::shared_ptr<Expression> Parser::parseEnvDelAttr() {
    advance(); // env_del_attr
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvDelAttrExpr>(name);
}

std::shared_ptr<Expression> Parser::parseEnvListAttrs() {
    advance(); // env_list_attrs
    expect(TokenType::LPAREN, "(");
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvListAttrsExpr>();
}

std::shared_ptr<Expression> Parser::parseEnvGetName() {
    advance(); // env_get_name
    expect(TokenType::LPAREN, "(");
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvGetNameExpr>();
}

std::shared_ptr<Expression> Parser::parseEnvSetName() {
    advance(); // env_set_name
    expect(TokenType::LPAREN, "(");
    auto name = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvSetNameExpr>(name);
}

std::shared_ptr<Expression> Parser::parseEnvGetDesc() {
    advance(); // env_get_desc
    expect(TokenType::LPAREN, "(");
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvGetDescExpr>();
}

std::shared_ptr<Expression> Parser::parseEnvSetDesc() {
    advance(); // env_set_desc
    expect(TokenType::LPAREN, "(");
    auto desc = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvSetDescExpr>(desc);
}

std::shared_ptr<Expression> Parser::parseEnvGetPath() {
    advance(); // env_get_path
    expect(TokenType::LPAREN, "(");
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvGetPathExpr>();
}

std::shared_ptr<Expression> Parser::parseEnvSwitchParent() {
    advance(); // env_switch_parent
    expect(TokenType::LPAREN, "(");
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvSwitchParentExpr>(":father");
}

std::shared_ptr<Expression> Parser::parseEnvSwitchPath() {
    advance(); // env_switch_path
    expect(TokenType::LPAREN, "(");
    auto path = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvSwitchPathExpr>(path);
}

std::shared_ptr<Expression> Parser::parseEnvListTree() {
    advance(); // env_list_tree
    expect(TokenType::LPAREN, "(");
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvListTreeExpr>(":tree");
}

std::shared_ptr<Expression> Parser::parseEnvFind() {
    advance(); // env_find
    expect(TokenType::LPAREN, "(");
    auto pattern = parseExpression();
    expect(TokenType::RPAREN, ")");
    return std::make_shared<EnvFindExpr>(pattern);
}


// 为 ScriptExporter 添加环境操作的导出支持
// 注意：需要将 exportExpression 方法拆分，或者添加一个专门的辅助方法

// 如果 exportExpression 可以扩展，在 ScriptExporter 类中添加：
bool ScriptExporter::exportEnvExpression(const std::shared_ptr<Expression>& expr) {
    bool bFind = true;
    if (auto envCreate = std::dynamic_pointer_cast<EnvCreateExpr>(expr)) {
        output << "env_create(";
        exportExpression(envCreate->nameExpr);
        output << ", ";
        exportExpression(envCreate->descExpr);
        output << ")";
    }
    else if (auto envDelete = std::dynamic_pointer_cast<EnvDeleteExpr>(expr)) {
        output << "env_delete(";
        exportExpression(envDelete->nameExpr);
        output << ")";
    }
    else if (auto envHas = std::dynamic_pointer_cast<EnvHasExpr>(expr)) {
        output << "env_has(";
        exportExpression(envHas->nameExpr);
        output << ")";
    }
    else if (auto envList = std::dynamic_pointer_cast<EnvListExpr>(expr)) {
        output << "env_list()";
    }
    else if (auto envSwitch = std::dynamic_pointer_cast<EnvSwitchExpr>(expr)) {
        output << "env_switch(";
        exportExpression(envSwitch->nameExpr);
        output << ")";
    }
    else if (auto envAddAttr = std::dynamic_pointer_cast<EnvAddAttrExpr>(expr)) {
        output << "env_add_" << envAddAttr->typeName << "(";
        exportExpression(envAddAttr->nameExpr);
        output << ", ";
        exportExpression(envAddAttr->valueExpr);
        output << ", ";
        exportExpression(envAddAttr->descExpr);
        output << ")";
    }
    else if (auto envHasAttr = std::dynamic_pointer_cast<EnvHasAttrExpr>(expr)) {
        output << "env_has_attr(";
        exportExpression(envHasAttr->nameExpr);
        output << ")";
    }
    else if (auto envGetAttr = std::dynamic_pointer_cast<EnvGetAttrExpr>(expr)) {
        output << (envGetAttr->typeName.empty() ? "env_get(" : "env_get_" + envGetAttr->typeName + "(");
        exportExpression(envGetAttr->nameExpr);
        output << ")";
    }
    else if (auto envSetAttr = std::dynamic_pointer_cast<EnvSetAttrExpr>(expr)) {
        output << (envSetAttr->typeName.empty() ? "env_set(" : "env_set_" + envSetAttr->typeName + "(");
        exportExpression(envSetAttr->nameExpr);
        output << ", ";
        exportExpression(envSetAttr->valueExpr);
        output << ")";
    }
    else if (auto envDelAttr = std::dynamic_pointer_cast<EnvDelAttrExpr>(expr)) {
        output << "env_del_attr(";
        exportExpression(envDelAttr->nameExpr);
        output << ")";
    }
    else if (auto envListAttrs = std::dynamic_pointer_cast<EnvListAttrsExpr>(expr)) {
        output << "env_list_attrs()";
    }
    else if (auto envGetName = std::dynamic_pointer_cast<EnvGetNameExpr>(expr)) {
        output << "env_get_name()";
    }
    else if (auto envSetName = std::dynamic_pointer_cast<EnvSetNameExpr>(expr)) {
        output << "env_set_name(";
        exportExpression(envSetName->nameExpr);
        output << ")";
    }
    else if (auto envGetDesc = std::dynamic_pointer_cast<EnvGetDescExpr>(expr)) {
        output << "env_get_desc()";
    }
    else if (auto envSetDesc = std::dynamic_pointer_cast<EnvSetDescExpr>(expr)) {
        output << "env_set_desc(";
        exportExpression(envSetDesc->descExpr);
        output << ")";
    }
    else if (auto envGetPath = std::dynamic_pointer_cast<EnvGetPathExpr>(expr)) {
        output << "env_get_path()";
    }
    else if (auto envSwitchParent = std::dynamic_pointer_cast<EnvSwitchParentExpr>(expr)) {
        output << "env_switch_parent()";
    }
    else if (auto envSwitchPath = std::dynamic_pointer_cast<EnvSwitchPathExpr>(expr)) {
        output << "env_switch_path(";
        exportExpression(envSwitchPath->pathExpr);
        output << ")";
    }
    else if (auto envListTree = std::dynamic_pointer_cast<EnvListTreeExpr>(expr)) {
        output << "env_list_tree()";
    }
    else if (auto envFind = std::dynamic_pointer_cast<EnvFindExpr>(expr)) {
        output << "env_find(";
        exportExpression(envFind->patternExpr);
        output << ")";
    } else {
        bFind = false;
    }
    return bFind;
}

    
// 导入脚本文件（用于 IMPORT 宏）
void ScriptBuilder::importScript(const std::string& filePath, const std::string& baseDir/* = ""*/) {
    // 构建完整路径
    std::string fullPath = filePath;
    if (!baseDir.empty() && filePath[0] != '/' && filePath[0] != '\\' && 
        (filePath.length() < 2 || filePath[1] != ':')) {
        fullPath = baseDir + "/" + filePath;
    }
    
    // 读取文件内容
    std::ifstream file(fullPath);
    if (!file.is_open()) {
        std::string errorMsg = "IMPORT 错误: 无法打开文件 '" + fullPath + "'\n"
            "  原始路径: " + filePath + "\n"
            "  基础目录: " + (baseDir.empty() ? "<当前目录>" : baseDir);
        throw std::runtime_error(errorMsg);
    }
    
    std::string content((std::istreambuf_iterator<char>(file)), 
                        std::istreambuf_iterator<char>());
    file.close();
    
    // 获取导入文件所在目录（用于嵌套导入）
    size_t lastSlash = fullPath.find_last_of("/\\");
    std::string importBaseDir = (lastSlash != std::string::npos) 
        ? fullPath.substr(0, lastSlash) : baseDir;
    
    // 处理导入文件中的 import 语句（传递文件名和行号信息）
    std::string processedContent = ScriptLoader::processImports(content, importBaseDir, fullPath, 1);
    
    // 解析并添加语句
    Lexer lexer(processedContent);
    auto tokens = lexer.tokenize();
    
    Parser parser(tokens);
    auto statements = parser.parseStatements();
    
    // 将解析出的语句添加到当前块
    for (auto& stmt : statements) {
        addStatement(stmt);
    }
}

} // namespace NL