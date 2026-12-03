#include "ir_gen.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// 表达式翻译结果：operand 描述值的来源，type 决定后续运算与访问宽度。
typedef struct
{
    IrOperand operand;
    DataType type;
} Value;

typedef struct
{
    IrProgram *program;          // 写入的 IR 容器，由调用者持有
    const SymbolTable *symbols;  // 读取语义阶段保存的符号信息
    int frameBytes;              // 当前函数已分配的栈帧字节数
    int nextLabel;               // 下一个可用的全程序标签编号
    int failed;                  // 分配或翻译失败后保持为 1
    IrOperand breakTarget;       // 最近一层循环或 switch 的出口
    IrOperand continueTarget;    // 最近一层循环的条件入口
} Generator;

static const IrOperand none = {IR_NONE, 0};

static Value generateExpression(Generator *gen, const SyntaxNode *node, int constant);
static void generateStatement(Generator *gen, const SyntaxNode *stmt);

/*
 * 判断 node 的文法节点名或 token 类别是否等于 name。空节点时返回 0。
 */
static int isNode(const SyntaxNode *node, const char *name)
{
    return node != NULL && strcmp(node->name, name) == 0;
}

/*
 * 在 node 的直接孩子中查找第一个名为 name 的节点。找不到返回 NULL。
 * 调用者传入有效的父节点，并通过返回的只读指针访问这棵已完成语义检查的树。
 */
static const SyntaxNode *findChild(const SyntaxNode *node, const char *name)
{
    for (size_t i = 0; i < node->childCount; i++)
    {
        if (isNode(node->children[i], name))
        {
            return node->children[i];
        }
    }
    return NULL;
}

/*
 * 将整数 value 包装为 IR_IMMEDIATE，供四元式直接使用。
 */
static IrOperand immediate(int value)
{
    return (IrOperand){IR_IMMEDIATE, value};
}

/*
 * 将整数 value 包装为立即数，并附上 type 类型，返回一个表达式翻译结果。
 */
static Value immediateValue(DataType type, int value)
{
    return (Value){immediate(value), type};
}

/*
 * 把失败状态记入 gen，并返回一个类型为 TYPE_ERROR、操作数为空的 Value。
 * 这样调用者可以结束当前表达式的翻译，外层也能统一检查 gen->failed。
 */
static Value failValue(Generator *gen)
{
    gen->failed = 1;
    return (Value){none, TYPE_ERROR};
}

/*
 * 用 op、a、b、result 构造一条四元式并追加到 gen 的指令表。
 * 已有失败时停止追加。追加失败时将状态写入 gen->failed，交给上层统一处理。
 */
static void emit(Generator *gen, IrOpcode op, IrOperand a, IrOperand b, IrOperand result)
{
    if (!gen->failed && !emitIr(gen->program, (IrQuad){op, a, b, result}))
    {
        gen->failed = 1;
    }
}

/*
 * 根据 identifier 在语义阶段绑定的 symbolId 查询符号。
 * 编号从 1 开始，访问符号表时减一，可取得类型、种类或函数签名。
 */
static const Symbol *getSymbol(const Generator *gen, const SyntaxNode *identifier)
{
    return &gen->symbols->symbols[identifier->symbolId - 1];
}

/*
 * 将 identifier 的 symbolId 包装成 IR_OBJECT。
 * 该编号可直接索引 IR 对象表，供取地址、读值和写值指令使用。
 */
static IrOperand getObject(const SyntaxNode *identifier)
{
    return (IrOperand){IR_OBJECT, (int)identifier->symbolId};
}

/*
 * 判断 type 是否为 int[] 或 char[]，调用者用它区分标量和一维数组。
 */
static int isArray(DataType type)
{
    return type == TYPE_INT_ARRAY || type == TYPE_CHAR_ARRAY;
}

/*
 * 返回数组类型 type 的元素类型。下标访问后用这个类型决定读写宽度。
 */
static DataType elementType(DataType type)
{
    return type == TYPE_INT_ARRAY ? TYPE_INT : TYPE_CHAR;
}

/*
 * 返回 type 对应值的字节数。char 及其数组元素宽 1 字节，int 及其数组元素宽 4 字节。
 * 数组形参在自己的槽中存四字节地址，槽的宽度在分配形参时单独处理。
 */
static int byteWidth(DataType type)
{
    return type == TYPE_CHAR || type == TYPE_CHAR_ARRAY ? 1 : 4;
}

/*
 * 在 gen 的当前函数栈帧中预留 length 个元素，每个 width 字节。
 * 按 width 对齐起点，检查整体大小，再更新已分配字节数并返回起点相对 $fp 的偏移。
 * 每个函数从偏移 8 开始分配，前两个字为旧帧指针和返回地址留位。
 */
static int reserveFrame(Generator *gen, int length, int width)
{
    int64_t base = ((int64_t)gen->frameBytes + width - 1) / width * width;
    int64_t end = base + (int64_t)length * width;
    if (end > INT_MAX - 7)
    {
        gen->failed = 1;
        return 0;
    }

    gen->frameBytes = (int)end;
    return (int)base;
}

/*
 * 在当前函数的 gen 栈帧中为一个临时值申请四字节。
 * 将返回的帧内偏移包装成 IR_TEMP，可保存整数、零扩展后的字符或地址。
 */
static IrOperand newTemporary(Generator *gen)
{
    return (IrOperand){IR_TEMP, reserveFrame(gen, 1, 4)};
}

/*
 * 从 gen 取得一个新的、全程序唯一的跳转标签编号，并增加编号计数。
 * 编号无法继续增长时设置失败状态，并返回空操作数。
 */
static IrOperand newLabel(Generator *gen)
{
    if (gen->nextLabel == INT_MAX)
    {
        gen->failed = 1;
        return none;
    }
    return (IrOperand){IR_LABEL, gen->nextLabel++};
}

/*
 * 在 gen 的当前指令位置定义标签 target，发出 IR_MARK。标签保存在 result 字段。
 */
static void mark(Generator *gen, IrOperand target)
{
    emit(gen, IR_MARK, none, none, target);
}

/*
 * 发出无条件跳转 IR_JUMP，运行时将控制流交给 result 中的标签 target。
 */
static void jump(Generator *gen, IrOperand target)
{
    emit(gen, IR_JUMP, none, none, target);
}

/*
 * 将反斜杠后面的 code 解码为一个字节，供字符串和字符字面量使用。
 * 例如 n 表示换行、0 表示零字节，普通字符按原值返回。
 */
static unsigned char decodeEscape(unsigned char code)
{
    switch (code)
    {
        case 'n': return '\n';
        case 't': return '\t';
        case 'r': return '\r';
        case '0': return '\0';
        default: return code;
    }
}

/*
 * 解码带引号的字符串 token。gen 持有失败状态，literal 是原始拼写。
 * 跳过首尾引号，逐字节处理反斜杠转义，返回新缓冲区和有效字节数。
 * 缓冲区由调用者释放。后端写字符串时根据长度另补终止零字节。
 */
static IrString decodeString(Generator *gen, const char *literal)
{
    size_t rawLength = strlen(literal);
    unsigned char *bytes = malloc(rawLength);
    if (bytes == NULL)
    {
        gen->failed = 1;
        return (IrString){0};
    }

    size_t length = 0;
    for (size_t i = 1; i + 1 < rawLength; i++)
    {
        unsigned char ch = (unsigned char)literal[i];
        if (ch == '\\' && i + 2 < rawLength)
        {
            ch = decodeEscape((unsigned char)literal[++i]);
        }
        bytes[length++] = ch;
    }
    return (IrString){bytes, length};
}

/*
 * 把 INTCON 或 CHARCON 终结符节点 token 变成带类型的立即数。
 * 字符从原文取字节或解码转义，整数逐位累积成 32 位值。前缀负号由外层 UnaryExp 处理。
 */
static Value generateNumber(const SyntaxNode *token)
{
    const char *text = token->token->value;
    if (isNode(token, "CHARCON"))
    {
        int value = text[1] == '\\' ? decodeEscape((unsigned char)text[2])
                                    : (unsigned char)text[1];
        return immediateValue(TYPE_CHAR, value);
    }

    // 用无符号运算读取 32 位字，负号由其外层 UnaryExp 翻译。
    uint32_t word = 0;
    for (const char *digit = text; *digit != '\0'; digit++)
    {
        word = word * 10u + (unsigned int)(*digit - '0');
    }
    int value = word <= INT32_MAX ? (int)word : -1 - (int)(UINT32_MAX - word);
    return immediateValue(TYPE_INT, value);
}

/*
 * 根据 operatorNode 的 token 类别查找二元运算的 IR 操作码。
 * 未匹配时返回 IR_MOVE 作为查找失败的标记，上层会按翻译失败处理。
 */
static IrOpcode binaryOpcode(const SyntaxNode *operatorNode)
{
    static const struct
    {
        const char *token;
        IrOpcode op;
    } operators[] = {
        {"PLUS", IR_ADD}, {"MINU", IR_SUB}, {"MULT", IR_MUL}, {"DIV", IR_DIV},
        {"MOD", IR_MOD}, {"EQL", IR_EQ}, {"NEQ", IR_NE}, {"LSS", IR_LT},
        {"LEQ", IR_LE}, {"GRE", IR_GT}, {"GEQ", IR_GE}
    };

    for (size_t i = 0; i < sizeof(operators) / sizeof(operators[0]); i++)
    {
        if (isNode(operatorNode, operators[i].token))
        {
            return operators[i].op;
        }
    }
    return IR_MOVE;
}

/*
 * 翻译一项运算。op 选运算，left 和 right 是已经翻译的值，type 指定结果类型。
 * constant 为真时直接求值并返回立即数，否则申请临时槽并发出四元式。
 * 若普通运算产生 char，则在同一结果槽追加 TRUNC_CHAR，保留结果的低 8 位。
 */
static Value generateOperation(Generator *gen, IrOpcode op, Value left, Value right,
                               DataType type, int constant)
{
    if (gen->failed)
    {
        return (Value){none, TYPE_ERROR};
    }
    if (constant)
    {
        int value;
        if (!evaluateIrOperation(op, left.operand.value, right.operand.value, &value))
        {
            return failValue(gen);
        }
        return immediateValue(type, type == TYPE_CHAR ? value & 255 : value);
    }

    IrOperand result = newTemporary(gen);
    emit(gen, op, left.operand, right.operand, result);
    if (type == TYPE_CHAR && op != IR_TRUNC_CHAR)
    {
        // char 算术逐步按 8 位无符号值回绕。
        emit(gen, IR_TRUNC_CHAR, result, none, result);
    }
    return (Value){result, type};
}

/*
 * 取得数组 object 的基址，并将地址保存到 gen 的一个新临时槽。
 * 普通数组发 ADDR。数组形参的本地槽保存传入的地址，用四字节 LOAD 取出。
 */
static IrOperand arrayBase(Generator *gen, IrOperand object)
{
    IrOperand base = newTemporary(gen);
    const IrObject *storage = &gen->program->objects[object.value];

    // 数组形参的槽位中保存四字节指针。数组对象本身使用它的起始地址。
    if (storage->isArrayParameter)
    {
        emit(gen, IR_LOAD, object, immediate(4), base);
    }
    else
    {
        emit(gen, IR_ADDR, object, none, base);
    }
    return base;
}

/*
 * 从数组基址 base 和下标 index 求元素地址。width 是数组元素的字节数。
 * 发 INDEX_BYTE 或 INDEX_WORD 表示 base + index * width，返回存放这个地址的临时槽。
 */
static IrOperand indexAddress(Generator *gen, IrOperand base, IrOperand index, int width)
{
    IrOperand address = newTemporary(gen);
    emit(gen, width == 1 ? IR_INDEX_BYTE : IR_INDEX_WORD, base, index, address);
    return address;
}

/*
 * 为左值节点 lval 生成地址引用。标量返回对象编号，数组整体返回基址。
 * 带下标时先翻译下标表达式，再由 indexAddress 发出元素寻址指令。
 */
static IrOperand generateAddress(Generator *gen, const SyntaxNode *lval)
{
    const SyntaxNode *identifier = lval->children[0];
    const Symbol *symbol = getSymbol(gen, identifier);
    IrOperand object = getObject(identifier);
    if (!isArray(symbol->type))
    {
        return object;
    }

    IrOperand base = arrayBase(gen, object);
    const SyntaxNode *index = findChild(lval, "Exp");
    if (index == NULL)
    {
        return base;
    }
    Value subscript = generateExpression(gen, index, 0);
    return indexAddress(gen, base, subscript.operand, byteWidth(symbol->type));
}

/*
 * 在表达式中翻译 lval。constant 指定是编译期取常量，还是运行时取值。
 * 编译期从已登记的 const 初值表求值。运行时先求地址，数组整体保留地址，标量或单个元素再发 LOAD。
 */
static Value generateLVal(Generator *gen, const SyntaxNode *lval, int constant)
{
    const SyntaxNode *identifier = lval->children[0];
    const Symbol *symbol = getSymbol(gen, identifier);
    const SyntaxNode *index = findChild(lval, "Exp");
    DataType type = index == NULL ? symbol->type : elementType(symbol->type);
    if (constant)
    {
        const IrObject *object = &gen->program->objects[identifier->symbolId];
        if (symbol->kind != SYMBOL_CONST || object->width == 0 || isArray(type))
        {
            return failValue(gen);
        }

        // 标量取第 0 项，常量数组下标也必须先在编译期求值。
        int pos = index == NULL ? 0 : generateExpression(gen, index, 1).operand.value;
        if (gen->failed || pos < 0 || pos >= object->length)
        {
            return failValue(gen);
        }
        // 在声明长度内但未显式初始化的常量数组元素按 0 查询。
        int value = (size_t)pos < object->initialCount ? object->initial[pos] : 0;
        return immediateValue(type, value);
    }

    IrOperand address = generateAddress(gen, lval);
    if (isArray(type))
    {
        return (Value){address, type};
    }
    // 此时有了地址，再读取内存，将取出的值放进独立临时槽。
    IrOperand result = newTemporary(gen);
    emit(gen, IR_LOAD, address, immediate(byteWidth(type)), result);
    return (Value){result, type};
}

/*
 * 为函数调用或 printf 翻译实参。node 是实参所在的父节点。
 * first 是第一个 Exp 的直接孩子下标，count 是实参数量。按源码从左到右翻译，跳过逗号。
 * 成功时返回调用者负责释放的 Value 数组。零参数或失败时返回 NULL，失败另由 gen->failed 标识。
 */
static Value *generateArguments(Generator *gen, const SyntaxNode *node,
                                size_t first, size_t count)
{
    if (count == 0)
    {
        return NULL;
    }
    if (count > SIZE_MAX / sizeof(Value))
    {
        gen->failed = 1;
        return NULL;
    }

    Value *args = malloc(count * sizeof(Value));
    if (args == NULL)
    {
        gen->failed = 1;
        return NULL;
    }
    for (size_t i = 0; i < count && !gen->failed; i++)
    {
        // Exp 与逗号交替，相邻两个实参的直接孩子下标相差 2。
        args[i] = generateExpression(gen, node->children[first + 2 * i], 0);
    }
    if (gen->failed)
    {
        free(args);
        return NULL;
    }
    return args;
}

/*
 * 将语义符号 symbol 代表的内建函数转换为 READ 或 PRINT 四元式。args 是已求值实参。
 * get_int 和 get_char 分配结果槽。get_string 带目标地址和长度。输出操作使用实参值或地址并返回 void 类型。
 */
static Value generateBuiltin(Generator *gen, const Symbol *symbol, const Value *args)
{
    const char *name = symbol->name;
    if (strcmp(name, "get_int") == 0 || strcmp(name, "get_char") == 0)
    {
        IrOperand result = newTemporary(gen);
        emit(gen, symbol->type == TYPE_INT ? IR_READ_INT : IR_READ_CHAR, none, none, result);
        return (Value){result, symbol->type};
    }

    if (strcmp(name, "get_string") == 0)
    {
        emit(gen, IR_READ_STRING, args[0].operand, args[1].operand, none);
    }
    else
    {
        IrOpcode op = IR_PRINT_STRING;
        if (strcmp(name, "put_int") == 0)
        {
            op = IR_PRINT_INT;
        }
        else if (strcmp(name, "put_char") == 0)
        {
            op = IR_PRINT_CHAR;
        }
        emit(gen, op, args[0].operand, none, none);
    }
    return (Value){none, TYPE_VOID};
}

/*
 * 翻译 node 中的函数调用。先从符号表取签名，再按源码顺序求实参。
 * 内建函数走专门的读写翻译。普通函数逆序发 ARG 后发 CALL，并为有返回值的函数分配结果槽。
 * 返回描述调用结果的 Value。有返回值的调用可供后续表达式或赋值使用。
 */
static Value generateCall(Generator *gen, const SyntaxNode *node)
{
    const SyntaxNode *identifier = node->children[0];
    const Symbol *symbol = getSymbol(gen, identifier);
    size_t count = symbol->paramCount;
    if (count > (size_t)INT_MAX / 4)
    {
        return failValue(gen);
    }
    // 先完整翻译各实参中的调用，随后才为本次调用发出 ARG。
    Value *args = generateArguments(gen, findChild(node, "FuncRParams"), 0, count);
    if (gen->failed)
    {
        return (Value){none, TYPE_ERROR};
    }

    Value result;
    if (symbol->isBuiltin)
    {
        result = generateBuiltin(gen, symbol, args);
    }
    else
    {
        // 逆序压栈后，第一个参数位于被调用函数入口处的 $sp。
        for (size_t i = count; i > 0; i--)
        {
            emit(gen, IR_ARG, args[i - 1].operand, none, none);
        }
        IrOperand target = {IR_FUNCTION, (int)identifier->symbolId};
        IrOperand destination = symbol->type == TYPE_VOID ? none : newTemporary(gen);
        // CALL 保存实参数量，后端据此在返回后回收本次调用的参数区。
        emit(gen, IR_CALL, target, immediate((int)count), destination);
        result = (Value){destination, symbol->type};
    }
    free(args);
    return result;
}

/*
 * 递归翻译表达式节点 node，返回操作数及其类型。constant 为真时求编译期常量。
 * 字面量、左值、调用和一元运算各自处理。二元运算先翻译左右子树，再生成当前运算。
 * 表达式所用的优先级和结合性来自语法树。条件中的 && 和 || 由 generateCondition 单独翻译。
 */
static Value generateExpression(Generator *gen, const SyntaxNode *node, int constant)
{
    if (gen->failed || node == NULL)
    {
        return failValue(gen);
    }
    if (isNode(node, "INTCON") || isNode(node, "CHARCON"))
    {
        return generateNumber(node);
    }
    if (isNode(node, "LVal"))
    {
        return generateLVal(gen, node, constant);
    }
    // 单孩子的文法包装层直接转给孩子，无需为该层单独发 IR。
    if (node->childCount == 1)
    {
        return generateExpression(gen, node->children[0], constant);
    }

    if (isNode(node, "UnaryExp"))
    {
        const SyntaxNode *first = node->children[0];
        if (isNode(first, "IDENFR"))
        {
            return constant ? failValue(gen) : generateCall(gen, node);
        }
        if (isNode(first, "LPARENT"))
        {
            // 显式转换的四个孩子为左括号、BType、右括号和操作数。
            Value value = generateExpression(gen, node->children[3], constant);
            if (isNode(node->children[1]->children[0], "CHARTK"))
            {
                return generateOperation(gen, IR_TRUNC_CHAR, value,
                                         (Value){none, TYPE_VOID}, TYPE_CHAR, constant);
            }
            // 所有 char 值已做零扩展，转为 int 只需改变类型。
            value.type = TYPE_INT;
            return value;
        }

        Value value = generateExpression(gen, node->children[1], constant);
        const SyntaxNode *op = first->children[0];
        Value zero = immediateValue(value.type, 0);
        if (isNode(op, "PLUS"))
        {
            return value;
        }
        if (isNode(op, "MINU"))
        {
            // 用二元减法 0 - x 实现一元负号。
            return generateOperation(gen, IR_SUB, zero, value, value.type, constant);
        }
        // 逻辑非 !x 等价于和 0 比较是否相等，结果类型为 int。
        return generateOperation(gen, IR_EQ, value, zero, TYPE_INT, constant);
    }

    if (isNode(node, "PrimaryExp"))
    {
        // 括号表达式的中间孩子是括号内的 Exp。
        return generateExpression(gen, node->children[1], constant);
    }
    if (node->childCount == 3)
    {
        IrOpcode op = binaryOpcode(node->children[1]);
        if (op == IR_MOVE)
        {
            return failValue(gen);
        }
        // 先翻译左子树，再翻译右子树。树本身已确定优先级和结合性。
        Value left = generateExpression(gen, node->children[0], constant);
        Value right = generateExpression(gen, node->children[2], constant);
        DataType type = op >= IR_EQ && op <= IR_GE ? TYPE_INT : left.type;
        return generateOperation(gen, op, left, right, type, constant);
    }
    return failValue(gen);
}

/*
 * 翻译一个变量或常量 definition。按语义类型决定对象宽度和长度，数组长度在编译期求值。
 * 全局和 static 对象的初值进入对象表供数据段输出。局部对象分配栈空间，运行时用 STORE 完成初始化。
 * 局部数组提供了部分初值时先清零，再依次写显式初值。
 */
static void generateDefinition(Generator *gen, const SyntaxNode *definition)
{
    const SyntaxNode *identifier = definition->children[0];
    const Symbol *symbol = getSymbol(gen, identifier);
    IrOperand reference = getObject(identifier);
    IrObject *object = &gen->program->objects[reference.value];
    int width = byteWidth(symbol->type);
    int array = isArray(symbol->type);
    int length = 1;
    if (array)
    {
        length = generateExpression(gen, findChild(definition, "ConstExp"), 1).operand.value;
    }
    if (gen->failed || length < 0 || length > INT_MAX / width)
    {
        gen->failed = 1;
        return;
    }

    // isGlobal 表示后端放入数据段。局部 static 也使用静态存储。
    object->isGlobal = symbol->scopeId == 1 || symbol->kind == SYMBOL_STATIC_VAR;
    object->width = width;
    object->length = length;
    if (!object->isGlobal)
    {
        object->offset = reserveFrame(gen, length, width);
    }

    const SyntaxNode *initializer = findChild(definition,
        symbol->kind == SYMBOL_CONST ? "ConstInitVal" : "InitVal");
    if (initializer == NULL || gen->failed)
    {
        return;
    }

    const SyntaxNode *string = findChild(initializer, "STRCON");
    IrString text = {0};
    size_t count = 0;
    if (string != NULL)
    {
        text = decodeString(gen, string->token->value);
        // 字符串初值解码后按数组容量截取，余下的元素走补零逻辑。
        count = text.length < (size_t)length ? text.length : (size_t)length;
    }
    else
    {
        for (size_t i = 0; i < initializer->childCount; i++)
        {
            const SyntaxNode *child = initializer->children[i];
            if (isNode(child, "Exp") || isNode(child, "ConstExp"))
            {
                count++;
            }
        }
    }

    // 静态存储对象和 const 的初值要可在编译期求出，普通局部初值用运行时指令。
    int constant = object->isGlobal || symbol->kind == SYMBOL_CONST;
    if (count > (size_t)length || count > SIZE_MAX / sizeof(int))
    {
        gen->failed = 1;
    }
    if (!gen->failed && constant && count > 0)
    {
        object->initial = malloc(count * sizeof(int));
        if (object->initial == NULL)
        {
            gen->failed = 1;
        }
    }

    // 部分初始化的局部数组需要补零。无初值的局部对象保留未定义初值。
    if (!object->isGlobal && array && count < (size_t)length)
    {
        emit(gen, IR_ZERO, reference, immediate(length * width), none);
    }

    IrOperand base = reference;
    if (!object->isGlobal && array && count > 0 && !gen->failed)
    {
        base = arrayBase(gen, reference);
    }
    size_t nextExpression = 0;
    for (size_t i = 0; i < count && !gen->failed; i++)
    {
        Value value;
        if (string != NULL)
        {
            value = immediateValue(TYPE_CHAR, text.bytes[i]);
        }
        else
        {
            const SyntaxNode *child = initializer->children[nextExpression++];
            while (!isNode(child, "Exp") && !isNode(child, "ConstExp"))
            {
                child = initializer->children[nextExpression++];
            }
            value = generateExpression(gen, child, constant);
        }
        if (constant && !gen->failed)
        {
            // 缓存已求得的初值，供数据段输出或后续常表达式引用。
            object->initial[object->initialCount++] = value.operand.value;
        }
        if (!object->isGlobal)
        {
            IrOperand address = array ? indexAddress(gen, base, immediate((int)i), width) : base;
            emit(gen, IR_STORE, value.operand, immediate(width), address);
        }
    }
    free(text.bytes);
}

/*
 * 处理一个声明节点 declaration，其中可包含多个常量或变量定义。
 * 按源码顺序将 ConstDef 和 VarDef 交给 generateDefinition。
 */
static void generateDeclaration(Generator *gen, const SyntaxNode *declaration)
{
    const SyntaxNode *items = declaration->children[0];
    for (size_t i = 0; i < items->childCount && !gen->failed; i++)
    {
        const SyntaxNode *child = items->children[i];
        if (isNode(child, "ConstDef") || isNode(child, "VarDef"))
        {
            generateDefinition(gen, child);
        }
    }
}

/*
 * 翻译函数体或嵌套语句块 block。跳过首尾花括号并逐个打开 BlockItem。
 * 声明进入 generateDeclaration，其他条目进入 generateStatement，保持源程序顺序。
 */
static void generateBlock(Generator *gen, const SyntaxNode *block)
{
    for (size_t i = 1; i + 1 < block->childCount && !gen->failed; i++)
    {
        const SyntaxNode *item = block->children[i]->children[0];
        if (isNode(item, "Decl"))
        {
            generateDeclaration(gen, item);
        }
        else
        {
            generateStatement(gen, item);
        }
    }
}

/*
 * 把 text 指向的 length 个普通文本字节写入字符串表，再发 PRINT_STRING。
 * 空片段直接跳过。登记成功后，用刚写回的编号构造 IR_STRING 操作数。
 */
static void emitText(Generator *gen, const unsigned char *text, size_t length)
{
    if (length == 0 || gen->failed)
    {
        return;
    }
    int id;
    if (!addIrString(gen->program, text, length, &id))
    {
        gen->failed = 1;
        return;
    }

    emit(gen, IR_PRINT_STRING, (IrOperand){IR_STRING, id}, none, none);
}

/*
 * 翻译 printf 语句 stmt。先求出实参，再把解码后的格式串按 %d、%c、%s 拆开。
 * 把普通文本段登记为字符串，把格式说明符对应的实参交给相应的打印指令。
 * 所有文本段登记完成后，释放原格式串缓冲区和临时实参数组。
 */
static void generatePrintf(Generator *gen, const SyntaxNode *stmt)
{
    // printf ( STRCON [ , Exp ] ... ) ;
    size_t count = (stmt->childCount - 5) / 2;
    Value *args = generateArguments(gen, stmt, 4, count);
    if (gen->failed)
    {
        return;
    }

    // 下标 2 是 STRCON。解码后 start 和 i 都以实际输出的字节为单位。
    IrString format = decodeString(gen, stmt->children[2]->token->value);
    size_t start = 0;
    size_t arg = 0;
    for (size_t i = 0; i + 1 < format.length && !gen->failed; i++)
    {
        if (format.bytes[i] != '%')
        {
            continue;
        }

        IrOpcode op;
        switch (format.bytes[i + 1])
        {
            case 'd': op = IR_PRINT_INT; break;
            case 'c': op = IR_PRINT_CHAR; break;
            case 's': op = IR_PRINT_STRING; break;
            default: continue;
        }
        if (arg == count)
        {
            gen->failed = 1;
            break;
        }

        // 遇到格式说明符，先输出它前面的普通文本，再输出当前实参。
        emitText(gen, format.bytes + start, i - start);
        emit(gen, op, args[arg++].operand, none, none);
        i++;
        // i 已越过百分号，下一段普通文本从说明符字母之后开始。
        start = i + 1;
    }
    if (arg != count)
    {
        gen->failed = 1;
    }
    if (!gen->failed && start < format.length)
    {
        emitText(gen, format.bytes + start, format.length - start);
    }
    // emitText 已将各片段复制进 IR 字符串表，原格式串缓冲区可以释放。
    free(format.bytes);
    free(args);
}

/*
 * 翻译条件子树 node。onTrue 和 onFalse 分别指定运行时条件成立或不成立的目标。
 * 对 && 或 || 为右子树创建独立入口，用左子树的跳转控制是否执行右侧，从而实现短路。
 * 其余条件先求出标量值，非零跳向 onTrue，零时跳向 onFalse。
 */
static void generateCondition(Generator *gen, const SyntaxNode *node,
                              IrOperand onTrue, IrOperand onFalse)
{
    if (gen->failed)
    {
        return;
    }
    int logicalAnd = isNode(node, "LAndExp");
    int logicalOr = isNode(node, "LOrExp");
    if (isNode(node, "Cond") || ((logicalAnd || logicalOr) && node->childCount == 1))
    {
        generateCondition(gen, node->children[0], onTrue, onFalse);
        return;
    }
    if (logicalAnd || logicalOr)
    {
        // && 仅在左侧为真时跳入右侧，|| 仅在左侧为假时跳入右侧。
        IrOperand rightLabel = newLabel(gen);
        generateCondition(gen, node->children[0],
                          logicalAnd ? rightLabel : onTrue,
                          logicalAnd ? onFalse : rightLabel);
        mark(gen, rightLabel);
        generateCondition(gen, node->children[2], onTrue, onFalse);
        return;
    }

    // 在叶级条件处才计算普通表达式，按结果是否非零选择出口。
    Value condition = generateExpression(gen, node, 0);
    emit(gen, IR_BRANCH_NE, condition.operand, immediate(0), onTrue);
    jump(gen, onFalse);
}

/*
 * 翻译 if 语句 stmt，为真分支、可选的 else 分支和结束位置设置标签。
 * 有 else 时，真分支执行完后跳过假分支，两个分支最终都走到同一结束位置。
 */
static void generateIf(Generator *gen, const SyntaxNode *stmt)
{
    IrOperand onTrue = newLabel(gen);
    IrOperand end = newLabel(gen);
    // 有 else 时额外有 ELSETK 和一个 Stmt，省略 else 时假分支直接跳到出口。
    int hasElse = stmt->childCount == 7;
    IrOperand onFalse = hasElse ? newLabel(gen) : end;

    generateCondition(gen, stmt->children[2], onTrue, onFalse);
    mark(gen, onTrue);
    generateStatement(gen, stmt->children[4]);
    if (hasElse)
    {
        jump(gen, end);
        mark(gen, onFalse);
        generateStatement(gen, stmt->children[6]);
    }
    mark(gen, end);
}

/*
 * 翻译 while 语句 stmt，生成条件入口、循环体入口和循环出口。
 * 翻译循环体时临时修改 break 和 continue 的目标，结束后恢复外层目标。
 */
static void generateWhile(Generator *gen, const SyntaxNode *stmt)
{
    IrOperand head = newLabel(gen);
    IrOperand body = newLabel(gen);
    IrOperand end = newLabel(gen);

    mark(gen, head);
    generateCondition(gen, stmt->children[2], body, end);
    mark(gen, body);

    IrOperand outerBreak = gen->breakTarget;
    IrOperand outerContinue = gen->continueTarget;
    // break 跳出循环，continue 回到条件判断，重新决定是否进入循环体。
    gen->breakTarget = end;
    gen->continueTarget = head;
    generateStatement(gen, stmt->children[4]);
    gen->breakTarget = outerBreak;
    gen->continueTarget = outerContinue;

    jump(gen, head);
    mark(gen, end);
}

/*
 * 翻译 switch 语句 stmt。只求一次选择值，先为各 case 生成匹配跳转，再按源码顺序摆放分支体。
 * 默认路径指向 default 或出口，省略 break 可自然落入下一分支。
 * 只临时替换 break 目标，循环内的 continue 仍使用所在循环的入口。
 */
static void generateSwitch(Generator *gen, const SyntaxNode *stmt)
{
    Value selector = generateExpression(gen, stmt->children[2], 0);
    // 去掉 switch、左右括号、选择表达式和左右花括号后，剩下的都是分支。
    size_t count = stmt->childCount - 6;
    if (count == 0 || gen->failed)
    {
        return;
    }
    if (count > SIZE_MAX / sizeof(IrOperand))
    {
        gen->failed = 1;
        return;
    }
    IrOperand *labels = malloc(count * sizeof(IrOperand));
    if (labels == NULL)
    {
        gen->failed = 1;
        return;
    }

    IrOperand end = newLabel(gen);
    IrOperand fallback = end;
    for (size_t i = 0; i < count; i++)
    {
        const SyntaxNode *branch = stmt->children[5 + i];
        labels[i] = newLabel(gen);
        if (isNode(branch->children[0], "DEFAULTTK"))
        {
            fallback = labels[i];
        }
        else
        {
            Value match = generateNumber(branch->children[1]->children[0]);
            emit(gen, IR_BRANCH_EQ, selector.operand, match.operand, labels[i]);
        }
    }
    // 所有 case 比较均未命中时跳到 default，省略 default 时跳到出口。
    jump(gen, fallback);

    // case 体按源码顺序排列，缺少 break 时自然执行下一个 case。
    IrOperand outerBreak = gen->breakTarget;
    gen->breakTarget = end;
    for (size_t i = 0; i < count && !gen->failed; i++)
    {
        const SyntaxNode *branch = stmt->children[5 + i];
        mark(gen, labels[i]);
        for (size_t j = 0; j < branch->childCount && !gen->failed; j++)
        {
            if (isNode(branch->children[j], "Stmt"))
            {
                generateStatement(gen, branch->children[j]);
            }
        }
    }
    gen->breakTarget = outerBreak;
    mark(gen, end);
    free(labels);
}

/*
 * 按 stmt 第一个孩子的类别分派语句。块、printf 和控制结构交给对应的翻译函数。
 * 赋值先求左侧地址和右侧值再发 STORE。表达式语句求值，return 发出 IR_RETURN。
 * break 和 continue 跳向 gen 当前记录的目标，空语句不产生指令。
 */
static void generateStatement(Generator *gen, const SyntaxNode *stmt)
{
    if (gen->failed)
    {
        return;
    }

    const SyntaxNode *first = stmt->children[0];
    if (isNode(first, "Block"))
    {
        generateBlock(gen, first);
    }
    else if (isNode(first, "LVal"))
    {
        const Symbol *symbol = getSymbol(gen, first->children[0]);
        // 左值只求写入地址，右侧表达式才生成要写入的值。
        IrOperand address = generateAddress(gen, first);
        Value value = generateExpression(gen, stmt->children[2], 0);
        emit(gen, IR_STORE, value.operand, immediate(byteWidth(symbol->type)), address);
    }
    else if (isNode(first, "Exp"))
    {
        generateExpression(gen, first, 0);
    }
    else if (isNode(first, "RETURNTK"))
    {
        const SyntaxNode *exp = findChild(stmt, "Exp");
        // return 带表达式时将值放入 arg1。空 return 使用空操作数。
        IrOperand value = exp == NULL ? none : generateExpression(gen, exp, 0).operand;
        emit(gen, IR_RETURN, value, none, none);
    }
    else if (isNode(first, "PRINTFTK"))
    {
        generatePrintf(gen, stmt);
    }
    else if (isNode(first, "IFTK"))
    {
        generateIf(gen, stmt);
    }
    else if (isNode(first, "WHILETK"))
    {
        generateWhile(gen, stmt);
    }
    else if (isNode(first, "SWITCHTK"))
    {
        generateSwitch(gen, stmt);
    }
    else if (isNode(first, "BREAKTK"))
    {
        jump(gen, gen->breakTarget);
    }
    else if (isNode(first, "CONTINUETK"))
    {
        jump(gen, gen->continueTarget);
    }
}

/*
 * 翻译函数定义 node。id 用于函数入口和返回标签，主函数用 0。
 * 先发出 FUNC_BEGIN，为形参分配槽并发 PARAM，再翻译函数体，最后发出 FUNC_END。
 * 局部对象和临时值都分配完成后，回填按 8 字节对齐的栈帧大小。
 */
static void generateFunction(Generator *gen, const SyntaxNode *node, int id)
{
    IrOperand function = {IR_FUNCTION, id};
    // 保存入口指令的下标，指令数组扩容后仍可以通过该下标回填。
    size_t entry = gen->program->size;
    gen->frameBytes = 8;
    emit(gen, IR_FUNC_BEGIN, function, none, none);

    const SyntaxNode *params = findChild(node, "FuncFParams");
    if (params != NULL)
    {
        int position = 0;
        for (size_t i = 0; i < params->childCount && !gen->failed; i += 2)
        {
            const SyntaxNode *identifier = findChild(params->children[i], "IDENFR");
            IrOperand reference = getObject(identifier);
            IrObject *object = &gen->program->objects[reference.value];
            DataType type = getSymbol(gen, identifier)->type;
            object->isArrayParameter = isArray(type);
            object->length = 1;
            // 数组形参的槽位放的是地址。即使元素为 char，地址仍宽 4 字节。
            object->width = object->isArrayParameter ? 4 : byteWidth(type);
            object->offset = reserveFrame(gen, 1, object->width);
            // PARAM 的 arg1 记录实参位置，result 指向本地形参槽。
            emit(gen, IR_PARAM, immediate(position++), none, reference);
        }
    }

    generateBlock(gen, findChild(node, "Block"));
    emit(gen, IR_FUNC_END, function, none, none);
    if (!gen->failed)
    {
        // 所有局部对象和临时值分配完成后，回填最终的栈帧大小。
        int frame = (gen->frameBytes + 7) / 8 * 8;
        gen->program->data[entry].arg2 = immediate(frame);
    }
}

/*
 * 代码生成入口。program 是已初始化的输出容器，root 是语义检查后的 CompUnit，symbols 提供符号绑定。
 * 先建立对象表并处理全局声明，再翻译 main 和其余函数，使 main 位于生成的指令段开头。
 * 成功返回 1。对象表分配或翻译失败时返回 0，容器由调用者统一释放。
 */
int generateIr(IrProgram *program, const SyntaxNode *root, const SymbolTable *symbols)
{
    if (symbols->symbolCount > (size_t)INT_MAX ||
        symbols->symbolCount >= SIZE_MAX / sizeof(IrObject))
    {
        return 0;
    }
    // 符号编号从 1 开始。多留第 0 项，代码生成可直接用编号索引。
    program->objects = calloc(symbols->symbolCount + 1, sizeof(IrObject));
    if (program->objects == NULL)
    {
        return 0;
    }
    program->objectCount = symbols->symbolCount + 1;

    Generator gen = {.program = program, .symbols = symbols};
    size_t firstFunction = 0;
    while (firstFunction < root->childCount && isNode(root->children[firstFunction], "Decl"))
    {
        generateDeclaration(&gen, root->children[firstFunction++]);
        if (gen.failed)
        {
            return 0;
        }
    }

    // main 先进入 .text，即使模拟器从首条指令开始运行也会进入主函数。
    generateFunction(&gen, root->children[root->childCount - 1], 0);
    for (size_t i = firstFunction; i + 1 < root->childCount && !gen.failed; i++)
    {
        const SyntaxNode *node = root->children[i];
        int id = (int)findChild(node, "IDENFR")->symbolId;
        generateFunction(&gen, node, id);
    }
    return !gen.failed;
}
