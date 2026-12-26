#ifndef IR_H
#define IR_H

#include <stddef.h>
#include <stdio.h>

typedef enum
{
    IR_NONE,
    IR_IMMEDIATE,
    IR_FUNCTION, // 0 为 main，其他编号来自语义符号表
    IR_STRING,   // 字符串表下标
    IR_OBJECT,   // 对象编号，对应全局、局部或形参的存储位置
    IR_TEMP,     // 临时值在当前栈帧中的字节偏移
    IR_LABEL
} IrOperandKind;

// kind 决定 value 是立即数、编号，还是临时槽相对 $fp 的偏移。
typedef struct
{
    IrOperandKind kind;
    int value;
} IrOperand;

typedef enum
{
    IR_FUNC_BEGIN, IR_FUNC_END, IR_PARAM, IR_ARG, IR_CALL, IR_RETURN,
    IR_MOVE, IR_ADDR, IR_INDEX_BYTE, IR_INDEX_WORD, IR_ZERO, IR_LOAD, IR_STORE,
    IR_ADD, IR_SUB, IR_MUL, IR_DIV, IR_MOD, IR_TRUNC_CHAR,
    IR_EQ, IR_NE, IR_LT, IR_LE, IR_GT, IR_GE,
    IR_MARK, IR_JUMP, IR_BRANCH_EQ, IR_BRANCH_NE,
    IR_READ_INT, IR_READ_CHAR, IR_READ_STRING,
    IR_PRINT_INT, IR_PRINT_CHAR, IR_PRINT_STRING
} IrOpcode;

/*
 * 四个字段依次是操作码、两个输入和结果。
 * LOAD/STORE 的 arg2 是字节宽度。STORE 的 result 表示写入的地址。
 * LABEL、JUMP 和条件跳转把标签放在 result，CALL 的 arg2 是实参数量。
 * FUNC_BEGIN 的两个参数是函数编号和帧大小，PARAM 的 arg1 是形参序号。
 */
typedef struct
{
    IrOpcode op;
    IrOperand arg1;
    IrOperand arg2;
    IrOperand result;
} IrQuad;

typedef struct
{
    unsigned char *bytes; // IR 拥有的独立字节副本，后端负责添加终止零字节
    size_t length;        // 有效字节数，以此为准读取 bytes
} IrString;

/*
 * 一个已分配存储的源程序符号。全局对象用独立标签，
 * 自动局部对象用 $fp + offset，数组形参在本地槽位保存地址。
 */
typedef struct
{
    int isGlobal;          // 全局或局部 static 对象放入数据段
    int isConst;           // 只读标量可以从编译期初值表传播，数组仍需保留地址
    int isArray;           // 数组实体必须保留可寻址的内存，即使长度只有 1
    int isArrayParameter;  // 形参槽内存的是传入的数组地址
    int offset;            // 栈对象相对当前 $fp 的字节偏移
    int width;             // 单项宽度，以字节计。0 表示表项未分配
    int length;            // 元素数，标量或形参槽为 1
    int *initial;           // 需要保存的编译期初值，内存由 IR 管理
    size_t initialCount;   // 显式保存的初值数量
} IrObject;

typedef struct
{
    int optimized;          // 只有经过 optimizeIr 才启用寄存器分配和指令选择优化
    IrQuad *data;           // 按翻译顺序保存的四元式
    size_t size;            // 有效指令数
    size_t capacity;        // 指令数组容量
    IrString *strings;      // sN 对应 strings[N]
    size_t stringCount;     // 已登记的字符串数
    size_t stringCapacity;  // 字符串表容量
    IrObject *objects;      // vN 对应 objects[N]，第 0 项保留
    size_t objectCount;     // 对象表总项数，含保留与未分配的项
} IrProgram;

void initIrProgram(IrProgram *program);
int emitIr(IrProgram *program, IrQuad quad);
int addIrString(IrProgram *program, const unsigned char *bytes, size_t length, int *id);
int evaluateIrOperation(IrOpcode op, int left, int right, int *result);
// 就地优化整份 IR。内部可能替换 data 数组，调用者应重新从 program 取指令，不能继续使用旧指针。
void optimizeIr(IrProgram *program);
int writeIr(FILE *output, const IrProgram *program);
void freeIrProgram(IrProgram *program);
int writeMips(FILE *output, const IrProgram *program);

#endif
