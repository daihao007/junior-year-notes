#include "ir.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * 初始化 IR 容器。program 指向调用者提供的结构体。
 * 将指令、字符串、对象三个表的指针和计数置零，为后续追加做准备。
 */
void initIrProgram(IrProgram *program)
{
    *program = (IrProgram){0};
}

/*
 * 为动态数组扩容。data 是原指针，capacity 指向可修改的容量，itemSize 是单项的字节数。
 * 先检查翻倍后的字节数是否溢出，首次分配 16 项，以后翻倍。
 * 成功时更新容量并返回新指针。失败返回 NULL，原容量和旧分配仍有效。
 */
static void *growArray(void *data, size_t *capacity, size_t itemSize)
{
    if (*capacity > SIZE_MAX / itemSize / 2)
    {
        // 容量翻倍后会超出 size_t 能表示的字节数，提前结束扩容。
        return NULL;
    }

    size_t next = *capacity == 0 ? 16 : *capacity * 2;
    void *larger = realloc(data, next * itemSize);
    if (larger != NULL)
    {
        // realloc 成功后才更新容量。分配失败时调用者仍持有原来的数组和容量。
        *capacity = next;
    }
    return larger;
}

/*
 * 将已构造好的四元式插入指令表中。program 是目标容器，quad 是待追加的指令。
 * 容量不足时先扩容，再写入下标 size，最后增加已用项数。成功返回 1，扩容失败返回 0。
 */
int emitIr(IrProgram *program, IrQuad quad)
{
    if (program->size == program->capacity)
    {
        // 已用项数等于容量，追加这条四元式前需要先扩展指令表。
        IrQuad *larger = growArray(program->data, &program->capacity, sizeof(IrQuad));
        if (larger == NULL)
        {
            // 扩容失败时报告插入失败，保留原指令表和已用项数。
            return 0;
        }
        program->data = larger;
    }

    program->data[program->size++] = quad;
    return 1;
}

/*
 * 把一段字节登记到 program 的字符串表。bytes 是起始地址，length 是有效字节数。
 * 先确保有空槽，再申请独立缓冲区并复制 length 个字节。调用者随后可以释放原缓冲区。
 * 用 stringCount 的旧值作为编号，经输出参数 *id 写回，再登记表项并增加计数。
 * 返回 1 表示成功，返回 0 表示编号超限或分配失败。编号 0 是有效的字符串引用。
 */
int addIrString(IrProgram *program, const unsigned char *bytes, size_t length, int *id)
{
    if (program->stringCount > (size_t)INT_MAX)
    {
        // 字符串表的下一项编号要写入 int 类型的 IR 操作数，超出范围时拒绝登记。
        return 0;
    }
    // 表容量按 IrString 项数计算，每项只记录字节指针和长度。
    if (program->stringCount == program->stringCapacity)
    {
        // 字符串表的表项已用满，先增加可登记的 IrString 项数。
        IrString *larger = growArray(
            program->strings, &program->stringCapacity, sizeof(IrString));
        if (larger == NULL)
        {
            // 字符串表扩容失败，原表和 stringCount 保持有效。
            return 0;
        }
        program->strings = larger;
    }

    // 文本片段按长度保存，可能来自格式串中间。MIPS 后端另加终止零。
    unsigned char *copy = malloc(length == 0 ? 1 : length);
    if (copy == NULL)
    {
        // 字节副本申请失败，当前字符串尚未登记，编号和计数尚未更新。
        return 0;
    }
    memcpy(copy, bytes, length);
    // 用旧计数作下标和输出编号，登记完成后空间才算已用。
    *id = (int)program->stringCount;
    program->strings[program->stringCount++] = (IrString){copy, length};
    return 1;
}

/*
 * 将 32 位无符号位模式 word 解释为有符号整数。
 * 高位为 0 时直接转换，高位为 1 时按补码计算负值，避免把超出范围的 unsigned 值直接转为 int。
 */
static int signedWord(uint32_t word)
{
    if (word <= INT32_MAX)
    {
        // 最高位为零，word 可以直接转换成 int。最高位为一的补码值由后面的公式计算。
        return (int)word;
    }
    return -1 - (int)(UINT32_MAX - word);
}

/*
 * 在编译期求一条 IR 运算的值。op 选运算，left 和 right 给输入，result 接收结果。
 * 加减乘先用 uint32_t 保留低 32 位，再转为有符号值。字符截断保留低 8 位。
 * 成功返回 1。除零、最小有符号数除以 -1 或不支持的操作返回 0。
 */
int evaluateIrOperation(IrOpcode op, int left, int right, int *result)
{
    switch (op)
    {
        case IR_ADD: *result = signedWord((uint32_t)left + (uint32_t)right); return 1;
        case IR_SUB: *result = signedWord((uint32_t)left - (uint32_t)right); return 1;
        case IR_MUL: *result = signedWord((uint32_t)left * (uint32_t)right); return 1;
        case IR_DIV:
        case IR_MOD:
            if (right == 0 || (left == INT32_MIN && right == -1))
            {
                // 除数为零，或 INT32_MIN 除以 -1 时，宿主 C 的有符号除法无法合法求值。
                return 0;
            }
            *result = op == IR_DIV ? left / right : left % right;
            return 1;
        case IR_TRUNC_CHAR: *result = left & 255; return 1;
        case IR_EQ: *result = left == right; return 1;
        case IR_NE: *result = left != right; return 1;
        case IR_LT: *result = left < right; return 1;
        case IR_LE: *result = left <= right; return 1;
        case IR_GT: *result = left > right; return 1;
        case IR_GE: *result = left >= right; return 1;
        default: return 0;
    }
}

/*
 * 对 program 做就地常量折叠。逐条检查四元式，仅尝试计算立即数操作数。
 * 求值成功后将原指令改为 MOVE，arg1 改为求得的常量，arg2 清空，result 保持原槽位。
 * 这样后续指令仍能从同一位置读取结果，控制流与栈帧布局也沿用生成阶段的记录。
 */
void optimizeIr(IrProgram *program)
{
    for (size_t i = 0; i < program->size; i++)
    {
        IrQuad *quad = &program->data[i];
        int result;
        if (quad->arg1.kind == IR_IMMEDIATE &&
            (quad->arg2.kind == IR_IMMEDIATE || quad->op == IR_TRUNC_CHAR) &&
            evaluateIrOperation(quad->op, quad->arg1.value, quad->arg2.value, &result))
        {
            // 只折叠输入值已知且可成功求值的运算。字符截断只需要第一个立即数。
            quad->op = IR_MOVE;
            quad->arg1 = (IrOperand){IR_IMMEDIATE, result};
            quad->arg2 = (IrOperand){IR_NONE, 0};
        }
    }
}

/*
 * 将 op 映射成用于调试文件的指令名，返回静态字符串。
 * 例如 IR_MARK 显示为 LABEL。调用者传入已经生成的合法操作码。
 */
static const char *getIrOpcodeName(IrOpcode op)
{
    static const char *const names[] = {
        [IR_FUNC_BEGIN] = "FUNC_BEGIN", [IR_FUNC_END] = "FUNC_END",
        [IR_PARAM] = "PARAM", [IR_ARG] = "ARG", [IR_CALL] = "CALL",
        [IR_RETURN] = "RETURN", [IR_MOVE] = "MOVE", [IR_ADDR] = "ADDR",
        [IR_INDEX_BYTE] = "INDEX_BYTE", [IR_INDEX_WORD] = "INDEX_WORD",
        [IR_ZERO] = "ZERO", [IR_LOAD] = "LOAD", [IR_STORE] = "STORE",
        [IR_ADD] = "ADD", [IR_SUB] = "SUB", [IR_MUL] = "MUL",
        [IR_DIV] = "DIV", [IR_MOD] = "MOD", [IR_TRUNC_CHAR] = "TRUNC_CHAR",
        [IR_EQ] = "EQ", [IR_NE] = "NE", [IR_LT] = "LT", [IR_LE] = "LE",
        [IR_GT] = "GT", [IR_GE] = "GE", [IR_MARK] = "LABEL",
        [IR_JUMP] = "JUMP", [IR_BRANCH_EQ] = "BRANCH_EQ", [IR_BRANCH_NE] = "BRANCH_NE",
        [IR_READ_INT] = "READ_INT", [IR_READ_CHAR] = "READ_CHAR",
        [IR_READ_STRING] = "READ_STRING", [IR_PRINT_INT] = "PRINT_INT",
        [IR_PRINT_CHAR] = "PRINT_CHAR", [IR_PRINT_STRING] = "PRINT_STRING"
    };
    return names[op];
}

/*
 * 将 operand 写入 output。kind 决定 value 的显示方式。
 * 例如立即数 0 输出 0，字符串编号 0 输出 s0，空操作数输出短横线。
 */
static void writeIrOperand(FILE *output, IrOperand operand)
{
    switch (operand.kind)
    {
        case IR_NONE: fputc('-', output); break;
        case IR_IMMEDIATE: fprintf(output, "%d", operand.value); break;
        case IR_FUNCTION: fprintf(output, "f%d", operand.value); break;
        case IR_STRING: fprintf(output, "s%d", operand.value); break;
        case IR_OBJECT: fprintf(output, "v%d", operand.value); break;
        case IR_TEMP: fprintf(output, "t%d", operand.value); break;
        case IR_LABEL: fprintf(output, "L%d", operand.value); break;
    }
}

/*
 * 在指令列表后，向 output 打印 program 的字符串表和对象表。
 * 字符串逐字节显示。对象按编号列出全局初值或栈内偏移、元素宽度和长度。
 * 调试时可用 sN 查待打印的字节，用 vN 查变量或数组的存储位置。
 */
static void writeIrData(FILE *output, const IrProgram *program)
{
    if (program->stringCount > 0)
    {
        // 表里有字符串时打印标题，随后每个 sN 单独列出对应的字节。
        fputs("\n# Strings (bytes, excluding terminator)\n", output);
    }
    for (size_t i = 0; i < program->stringCount; i++)
    {
        const IrString *string = &program->strings[i];
        fprintf(output, "s%d:", (int)i);
        for (size_t j = 0; j < string->length; j++)
        {
            fprintf(output, " %u", (unsigned int)string->bytes[j]);
        }
        fputc('\n', output);
    }

    int heading = 0;
    for (size_t i = 1; i < program->objectCount; i++)
    {
        const IrObject *object = &program->objects[i];
        // 对象表按符号编号索引，只列出实际分配了存储的项。
        if (object->width == 0)
        {
            // 宽度为零表示这项没有分配对象存储，例如函数符号在对象表中留出的空项。
            continue;
        }
        if (!heading)
        {
            // 遇到第一个有效对象时写一次标题，后面的对象直接接在该标题下。
            fputs("\n# Objects\n", output);
            heading = 1;
        }
        if (object->isGlobal)
        {
            // 数据段对象打印显式初值，方便根据 vN 查看后端将写入的数据。
            fprintf(output, "v%d: data width=%d length=%d initial:", (int)i,
                    object->width, object->length);
            for (size_t j = 0; j < object->initialCount; j++)
            {
                fprintf(output, " %d", object->initial[j]);
            }
        }
        else
        {
            // 帧内对象打印相对 $fp 的偏移。数组形参另外标明该槽位存的是首地址。
            fprintf(output, "v%d: frame+%d width=%d length=%d%s", (int)i,
                    object->offset, object->width, object->length,
                    object->isArrayParameter ? " array-parameter" : "");
        }
        fputc('\n', output);
    }
}

/*
 * 向调用者打开的 output 写出 program。先逐项打印 op、arg1、arg2、result，再写数据表。
 * 用 ferror 检查写入状态，成功返回 1。打开和关闭输出流由调用者负责。
 */
int writeIr(FILE *output, const IrProgram *program)
{
    for (size_t i = 0; i < program->size; i++)
    {
        const IrQuad *quad = &program->data[i];
        fprintf(output, "(%s, ", getIrOpcodeName(quad->op));
        writeIrOperand(output, quad->arg1);
        fputs(", ", output);
        writeIrOperand(output, quad->arg2);
        fputs(", ", output);
        writeIrOperand(output, quad->result);
        fputs(")\n", output);
    }
    writeIrData(output, program);
    return ferror(output) == 0;
}

/*
 * 释放 program 拥有的内存。先释放各字符串的字节副本和对象的初值数组。
 * 再释放三个表本身，最后复位结构体，方便后续重新使用。
 */
void freeIrProgram(IrProgram *program)
{
    for (size_t i = 0; i < program->stringCount; i++)
    {
        free(program->strings[i].bytes);
    }
    for (size_t i = 0; i < program->objectCount; i++)
    {
        free(program->objects[i].initial);
    }
    free(program->objects);
    free(program->strings);
    free(program->data);
    initIrProgram(program);
}
