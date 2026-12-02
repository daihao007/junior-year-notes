#ifndef IR_GEN_H
#define IR_GEN_H

#include "ir.h"
#include "symbol.h"
#include "syntax_tree.h"

// 使用 symbols 中的绑定翻译 root，将指令和数据写入已初始化的 program。
// 返回 1 表示生成成功。调用者负责释放 program，包括失败时已生成的部分。
int generateIr(IrProgram *program, const SyntaxNode *root, const SymbolTable *symbols);

#endif
