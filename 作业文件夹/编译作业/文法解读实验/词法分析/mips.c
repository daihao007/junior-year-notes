#include "ir.h"

#include <limits.h>

typedef struct
{
    FILE *out;                  // 已打开的汇编输出流
    const IrProgram *program;   // 共用的只读 IR，其中包含字符串表和对象表
    int function;              // 当前 FUNC_BEGIN 设置的函数编号
    int frame;                 // 当前函数完整栈帧的字节数
} MipsWriter;

/*
 * 向 out 写一条基址访问。op 是访存指令名，reg 是数据寄存器，base 是基址寄存器，offset 是字节偏移。
 * 16 位有符号偏移可直接写进访存指令。超过范围时用 $t8 计算完整地址。
 */
static void stackAccess(FILE *out, const char *op, const char *reg,
                        const char *base, int offset)
{
    if (offset >= -32768 && offset <= 32767)
    {
        // 偏移能编码为 16 位有符号数，直接放进 op reg, offset(base) 的偏移字段。
        fprintf(out, "    %s %s, %d(%s)\n", op, reg, offset, base);
    }
    else
    {
        // 偏移较大，先在 $t8 中算出完整地址，再以 0($t8) 为地址执行读写。
        fprintf(out, "    li $t8, %d\n    addu $t8, %s, $t8\n    %s %s, 0($t8)\n",
                offset, base, op, reg);
    }
}

/*
 * 向 out 写出移动栈指针的指令，amount 是有符号字节数。负值预留空间，正值回收空间。
 * 小范围的 amount 用 addiu，大范围先装入 $t8，再用 addu 调整。
 */
static void adjustStack(FILE *out, int amount)
{
    if (amount == 0)
    {
        // 增量为零时直接返回，例如无参函数返回后可跳过参数区回收。
        return;
    }
    if (amount >= -32768 && amount <= 32767)
    {
        // 增量可用一条 addiu 编码。负值划出空间，正值回收空间。
        fprintf(out, "    addiu $sp, $sp, %d\n", amount);
    }
    else
    {
        // 增量超出 addiu 的立即数范围，先装进 $t8，再用寄存器加法更新 $sp。
        fprintf(out, "    li $t8, %d\n    addu $sp, $sp, $t8\n", amount);
    }
}

/*
 * 把 operand 表示的值送到 reg，并把对应汇编写入 out。
 * 立即数用 li，字符串引用用 la 得到数据标签的地址，临时值用 lw 从帧内取出。
 */
static void loadValue(FILE *out, const char *reg, IrOperand operand)
{
    if (operand.kind == IR_IMMEDIATE)
    {
        // 立即数的 value 就是要用的数，生成 li 把它交给目标寄存器。
        fprintf(out, "    li %s, %d\n", reg, operand.value);
    }
    else if (operand.kind == IR_STRING)
    {
        // 字符串操作数的 value 是编号，生成 la 取出对应 str_N 标签的首地址。
        fprintf(out, "    la %s, str_%d\n", reg, operand.value);
    }
    else
    {
        // 这里的操作数是 IR_TEMP。value 是帧内偏移，读出的四字节可以是数值或地址。
        stackAccess(out, "lw", reg, "$fp", operand.value);
    }
}

/*
 * 向 out 写出保存临时值的指令。reg 持有结果，temporary.value 是相对 $fp 的字节偏移。
 * 临时槽为四字节，因此用 sw 保存，供下一条四元式加载。
 */
static void saveTemporary(FILE *out, const char *reg, IrOperand temporary)
{
    stackAccess(out, "sw", reg, "$fp", temporary.value);
}

/*
 * 为 address 指定的存储位置取得有效地址，放进 reg。writer 提供对象表和输出流。
 * 全局对象按 obj_N 标签寻址，局部对象按 $fp 加偏移寻址。已算出的数组元素地址从临时槽装入。
 */
static void loadAddress(const MipsWriter *writer, const char *reg, IrOperand address)
{
    FILE *out = writer->out;
    if (address.kind != IR_OBJECT)
    {
        // 临时槽已保存算好的元素地址，交给 loadValue 读取这个地址值。
        loadValue(out, reg, address);
        return;
    }

    const IrObject *object = &writer->program->objects[address.value];
    if (object->isGlobal)
    {
        // 全局和局部 static 对象在数据段，通过 obj_N 标签取得实际地址。
        fprintf(out, "    la %s, obj_%d\n", reg, address.value);
    }
    else if (object->offset <= 32767)
    {
        // 局部对象的偏移是非负的。在 16 位有符号立即数范围内，用 addiu 计算 $fp 加偏移。
        fprintf(out, "    addiu %s, $fp, %d\n", reg, object->offset);
    }
    else
    {
        // 先用目标寄存器装入大偏移，再加 $fp。同一个寄存器最后保存完整地址。
        fprintf(out, "    li %s, %d\n    addu %s, $fp, %s\n",
                reg, object->offset, reg, reg);
    }
}

/*
 * 向 writer 的输出流写出对 address 的读写，op 选指令，reg 接收读出的值或提供要写入的值。
 * 局部对象直接使用帧内偏移。其余地址先装入 $t2，再用零偏移读写。
 */
static void objectAccess(const MipsWriter *writer, const char *op, const char *reg,
                         IrOperand address)
{
    if (address.kind == IR_OBJECT)
    {
        // IR_OBJECT 的 value 是对象表下标，可以用它查询存储位置。
        const IrObject *object = &writer->program->objects[address.value];
        if (!object->isGlobal)
        {
            // 普通局部对象已有固定的帧内偏移，可直接用 $fp 和该偏移生成读写指令。
            stackAccess(writer->out, op, reg, "$fp", object->offset);
            return;
        }
    }

    loadAddress(writer, "$t2", address);
    fprintf(writer->out, "    %s %s, 0($t2)\n", op, reg);
}

/*
 * 根据 program 的字符串表和对象表生成 .data，写到 out。
 * 字符串逐字节输出并补终止零。全局和静态对象按元素宽度输出初值，未显式给出的区域用 .space 预留。
 * 四字节对象先进行四字节对齐，便于后续使用 lw 和 sw。
 */
static void writeData(FILE *out, const IrProgram *program)
{
    fputs(".data\n", out);
    for (size_t i = 0; i < program->stringCount; i++)
    {
        const IrString *str = &program->strings[i];
        fprintf(out, "str_%d:\n", (int)i);
        // 用字节值传递文本，换行和引号无需再交给汇编器解释。
        for (size_t j = 0; j < str->length; j++)
        {
            fputs(j % 16 == 0 ? "    .byte " : ", ", out);
            fprintf(out, "%u", (unsigned int)str->bytes[j]);
            if (j % 16 == 15 || j + 1 == str->length)
            {
                // 每 16 个字节换行，最后一组不足 16 个字节时也换行，保证终止字节另起一行。
                fputc('\n', out);
            }
        }
        fputs("    .byte 0\n", out);
    }

    for (size_t i = 1; i < program->objectCount; i++)
    {
        const IrObject *object = &program->objects[i];
        if (!object->isGlobal)
        {
            // 普通局部对象在函数栈帧中，跳过它的数据段标签和初值输出。
            continue;
        }

        if (object->width == 4)
        {
            // 四字节对象从 2 的 2 次方字节边界开始，先对齐再写标签。
            fputs("    .align 2\n", out);
        }
        fprintf(out, "obj_%d:\n", (int)i);
        for (size_t j = 0; j < object->initialCount; j++)
        {
            if (j % 16 == 0)
            {
                // 每组首项先写汇编指示符。字符元素用 .byte，整数元素用 .word。
                fputs(object->width == 1 ? "    .byte " : "    .word ", out);
            }
            else
            {
                // 同一行第二项及其后的初值前加逗号，数值由下面的 fprintf 写出。
                fputs(", ", out);
            }
            fprintf(out, "%d", object->initial[j]);
            if (j % 16 == 15 || j + 1 == object->initialCount)
            {
                // 已经输出一组 16 项或整个对象的最后一个显式初值时，结束当前行。
                fputc('\n', out);
            }
        }
        int padding = (object->length - (int)object->initialCount) * object->width;
        if (padding > 0)
        {
            // 显式初值少于对象长度，按剩余元素数乘宽度，用 .space 留出剩余字节。
            fprintf(out, "    .space %d\n", padding);
        }
    }
}

/*
 * 将 FUNC_BEGIN 四元式 quad 翻译成函数入口。writer 记录当前函数编号和帧大小。
 * 发出入口标签、向下移动 $sp，普通函数保存调用者的 $fp 和返回地址 $ra，最后令 $fp 指向新帧。
 */
static void beginFunction(MipsWriter *writer, const IrQuad *quad)
{
    FILE *out = writer->out;
    writer->function = quad->arg1.value;
    writer->frame = quad->arg2.value;
    if (writer->function == 0)
    {
        // 函数编号 0 专门用于 main，输出汇编入口标签 main。
        fputs("main:\n", out);
    }
    else
    {
        // 普通函数以编号生成 fn_N，CALL 使用同一个编号定位函数入口。
        fprintf(out, "fn_%d:\n", writer->function);
    }
    // 帧大小由 IR 生成时回填，包含保存区、局部对象和临时槽。
    adjustStack(out, -writer->frame);
    if (writer->function != 0)
    {
        // 普通函数需要返回调用处，所以在更新 $fp 前先保存调用者的 $fp 和返回地址 $ra。
        // 递归和嵌套调用各有自己的返回地址及帧指针。
        fputs("    sw $fp, 0($sp)\n    sw $ra, 4($sp)\n", out);
    }
    fputs("    move $fp, $sp\n", out);
}

/*
 * 根据 writer 记录的当前函数输出统一尾声。
 * 普通函数恢复调用者的 $fp、$ra 和栈位置，然后 jr 返回。主函数通过 syscall 10 结束目标程序。
 */
static void endFunction(const MipsWriter *writer)
{
    FILE *out = writer->out;
    fprintf(out, "fn_end_%d:\n", writer->function);
    if (writer->function == 0)
    {
        // 主函数的统一出口调用 MARS 10 号服务，结束程序运行。
        fputs("    li $v0, 10\n    syscall\n", out);
    }
    else
    {
        // 先把本帧的 $fp 复制到 $sp，恢复旧 $fp 后仍可通过 $sp 读取保存的 $ra。
        // 从本帧起点取回旧 $fp 和 $ra，随后回收本帧并返回调用处。
        fputs("    move $sp, $fp\n    lw $fp, 0($sp)\n    lw $ra, 4($sp)\n", out);
        adjustStack(out, writer->frame);
        fputs("    jr $ra\n    nop\n", out);
    }
}

/*
 * 把 quad 中的二元运算写入 out。先把两个操作数装到 $t0 和 $t1，再按操作码选择指令。
 * 乘积低字和除法商从 LO 取，余数从 HI 取。比较结果为 0 或 1，最后用 sw 写进结果槽。
 */
static void writeBinary(FILE *out, const IrQuad *quad)
{
    loadValue(out, "$t0", quad->arg1);
    loadValue(out, "$t1", quad->arg2);
    switch (quad->op)
    {
        case IR_ADD: fputs("    addu $t0, $t0, $t1\n", out); break;
        case IR_SUB: fputs("    subu $t0, $t0, $t1\n", out); break;
        case IR_MUL: fputs("    mult $t0, $t1\n    mflo $t0\n", out); break;
        case IR_DIV: fputs("    div $t0, $t1\n    mflo $t0\n", out); break;
        case IR_MOD: fputs("    div $t0, $t1\n    mfhi $t0\n", out); break;
        case IR_EQ: fputs("    xor $t0, $t0, $t1\n    sltiu $t0, $t0, 1\n", out); break;
        case IR_NE: fputs("    xor $t0, $t0, $t1\n    sltu $t0, $zero, $t0\n", out); break;
        case IR_LT: fputs("    slt $t0, $t0, $t1\n", out); break;
        case IR_GT: fputs("    slt $t0, $t1, $t0\n", out); break;
        case IR_LE: fputs("    slt $t0, $t1, $t0\n    xori $t0, $t0, 1\n", out); break;
        case IR_GE: fputs("    slt $t0, $t0, $t1\n    xori $t0, $t0, 1\n", out); break;
        default: return;
    }
    saveTemporary(out, "$t0", quad->result);
}

/*
 * 把 quad 指定的读写转换成 MARS syscall，汇编写到 out。serial 用来生成唯一的字符串读取标签。
 * 打印参数放到 $a0，服务号放到 $v0。读取整数或字符的结果从 $v0 写回临时槽。
 * 读字符串同时传入缓冲区地址和长度，长度小于等于 1 的情况先单独处理。
 */
static void writeIo(FILE *out, const IrQuad *quad, int serial)
{
    switch (quad->op)
    {
        case IR_READ_INT:
        case IR_READ_CHAR:
            // MARS 的 5 号服务读整数，12 号服务读字符，结果都出现在 $v0。
            fprintf(out, "    li $v0, %d\n    syscall\n", quad->op == IR_READ_INT ? 5 : 12);
            if (quad->op == IR_READ_CHAR)
            {
                // 字符服务的结果需要收窄到一个字节。整数服务返回的 32 位结果直接保留。
                // 将读到的字符规范为 0 到 255 的无符号字节值。
                fputs("    andi $v0, $v0, 255\n", out);
            }
            saveTemporary(out, "$v0", quad->result);
            break;
        case IR_READ_STRING:
            loadValue(out, "$a1", quad->arg2);
            // 非正长度跳过，长度为 1 时只写终止零字节，均不读取输入。
            fprintf(out, "    blez $a1, read_end_%d\n    nop\n", serial);
            loadValue(out, "$a0", quad->arg1);
            fprintf(out, "    addiu $t0, $a1, -1\n    bne $t0, $zero, read_input_%d\n"
                         "    nop\n    sb $zero, 0($a0)\n    j read_end_%d\n    nop\n"
                         "read_input_%d:\n    li $v0, 8\n    syscall\nread_end_%d:\n",
                    serial, serial, serial, serial);
            break;
        case IR_PRINT_INT:
        case IR_PRINT_CHAR:
        case IR_PRINT_STRING:
            loadValue(out, "$a0", quad->arg1);
            fprintf(out, "    li $v0, %d\n    syscall\n",
                    quad->op == IR_PRINT_INT ? 1 : quad->op == IR_PRINT_CHAR ? 11 : 4);
            break;
        default:
            break;
    }
}

/*
 * 翻译一条四元式 quad。writer 保存输出流、对象表及当前函数状态，serial 用于辅助标签命名。
 * 按操作码分派函数调用、地址计算、访存、运算、跳转和读写。遇到超出支持范围的指令或参数偏移返回 0。
 */
static int writeInstruction(MipsWriter *writer, const IrQuad *quad, int serial)
{
    FILE *out = writer->out;
    switch (quad->op)
    {
        case IR_FUNC_BEGIN:
            beginFunction(writer, quad);
            break;
        case IR_FUNC_END:
            endFunction(writer);
            break;
        case IR_PARAM:
        {
            if (quad->arg1.value > (INT_MAX - writer->frame) / 4)
            {
                // 检查帧大小加实参序号乘四的结果能否放入 int，再计算实参偏移。
                return 0;
            }
            // 参数位于被调函数自己的帧之上，每个传入参数占 4 字节。
            int offset = writer->frame + 4 * quad->arg1.value;
            const IrObject *object = &writer->program->objects[quad->result.value];
            stackAccess(out, "lw", "$t0", "$fp", offset);
            stackAccess(out, object->width == 1 ? "sb" : "sw", "$t0", "$fp", object->offset);
            break;
        }
        case IR_ARG:
            loadValue(out, "$t0", quad->arg1);
            // 逆序压栈由生成器安排。这里每条 ARG 把一个字压入调用者栈。
            adjustStack(out, -4);
            fputs("    sw $t0, 0($sp)\n", out);
            break;
        case IR_CALL:
            fprintf(out, "    jal fn_%d\n    nop\n", quad->arg1.value);
            // 返回后由调用者回收参数区，arg2 是本次调用的实参数量。
            adjustStack(out, 4 * quad->arg2.value);
            if (quad->result.kind != IR_NONE)
            {
                // 非 void 调用的 CALL 带结果槽，把 $v0 写回调用者的临时槽供后续取值。
                saveTemporary(out, "$v0", quad->result);
            }
            break;
        case IR_RETURN:
            // 普通函数将返回值送入 $v0，主函数的尾声负责结束目标程序。
            if (writer->function != 0 && quad->arg1.kind != IR_NONE)
            {
                // 普通函数有返回值时装入 $v0。空 return 和 main 的 return 直接走统一出口。
                loadValue(out, "$v0", quad->arg1);
            }
            // 所有显式 return 汇合到同一段函数尾声。
            fprintf(out, "    j fn_end_%d\n    nop\n", writer->function);
            break;
        case IR_MOVE:
            loadValue(out, "$t0", quad->arg1);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_ADDR:
            loadAddress(writer, "$t0", quad->arg1);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_INDEX_BYTE:
        case IR_INDEX_WORD:
            loadValue(out, "$t0", quad->arg1);
            loadValue(out, "$t1", quad->arg2);
            if (quad->op == IR_INDEX_WORD)
            {
                // 整型下标要换算成字节偏移，稍后的 addu 才能把它与首地址相加。
                // 四字节元素的下标乘 4，得到从数组基址开始的字节偏移。
                fputs("    sll $t1, $t1, 2\n", out);
            }
            fputs("    addu $t0, $t0, $t1\n", out);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_ZERO:
        {
            // arg2 记录待清零的总字节数，按元素宽度递减，循环写入 0。
            int width = writer->program->objects[quad->arg1.value].width;
            loadAddress(writer, "$t0", quad->arg1);
            loadValue(out, "$t1", quad->arg2);
            fprintf(out, "zero_%d:\n    %s $zero, 0($t0)\n"
                         "    addiu $t0, $t0, %d\n    addiu $t1, $t1, %d\n"
                         "    bne $t1, $zero, zero_%d\n    nop\n",
                    serial, width == 1 ? "sb" : "sw", width, -width, serial);
            break;
        }
        case IR_LOAD:
            // 字节读取用 lbu 做零扩展，四字节读取用 lw。
            objectAccess(writer, quad->arg2.value == 1 ? "lbu" : "lw", "$t0", quad->arg1);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_STORE:
            loadValue(out, "$t0", quad->arg1);
            // STORE 的 result 是目标地址，arg2 决定写低一个字节或完整四字节。
            objectAccess(writer, quad->arg2.value == 1 ? "sb" : "sw", "$t0", quad->result);
            break;
        case IR_TRUNC_CHAR:
            loadValue(out, "$t0", quad->arg1);
            // 掩码 255 只留下低 8 位，供显式 char 转换和 char 算术使用。
            fputs("    andi $t0, $t0, 255\n", out);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
        case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
            writeBinary(out, quad);
            break;
        case IR_MARK:
            fprintf(out, "L%d:\n", quad->result.value);
            break;
        case IR_JUMP:
            fprintf(out, "    j L%d\n    nop\n", quad->result.value);
            break;
        case IR_BRANCH_EQ:
        case IR_BRANCH_NE:
            loadValue(out, "$t0", quad->arg1);
            loadValue(out, "$t1", quad->arg2);
            // 短分支只跳过紧邻的 j，因此目标即使超过分支位移范围也可达。
            fprintf(out, "    %s $t0, $t1, branch_skip_%d\n    nop\n"
                         "    j L%d\n    nop\nbranch_skip_%d:\n",
                    quad->op == IR_BRANCH_EQ ? "bne" : "beq", serial,
                    quad->result.value, serial);
            break;
        case IR_READ_INT: case IR_READ_CHAR: case IR_READ_STRING:
        case IR_PRINT_INT: case IR_PRINT_CHAR: case IR_PRINT_STRING:
            writeIo(out, quad, serial);
            break;
        default:
            return 0;
    }
    return 1;
}

/*
 * 将完整的 program 翻译为可交给 MARS 的汇编，写到调用者打开的 output。
 * 先写数据段和指令段声明，再按顺序翻译每条四元式，最后检查输出流是否报错。
 * 成功返回 1，翻译不支持或写入异常时返回 0。
 */
int writeMips(FILE *output, const IrProgram *program)
{
    if (program->size > (size_t)INT_MAX)
    {
        // 辅助标签用 int 类型的四元式序号命名，指令过多时结束翻译。
        return 0;
    }
    writeData(output, program);
    fputs("\n.text\n.globl main\n", output);

    MipsWriter writer = {.out = output, .program = program};
    for (size_t i = 0; i < program->size; i++)
    {
        if (!writeInstruction(&writer, &program->data[i], (int)i))
        {
            // 任一四元式翻译失败立即向调用者报告失败，停止生成后续汇编。
            return 0;
        }
    }
    return ferror(output) == 0;
}
