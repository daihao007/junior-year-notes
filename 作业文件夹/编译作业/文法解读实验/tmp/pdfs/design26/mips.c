#include "ir.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

// $t0..$t2 留作指令选择的工作寄存器，$t8 留给大偏移寻址。
static const char *const pool[] = {"$t3", "$t4", "$t5", "$t6", "$t7", "$t9"};
static const char *const saved[] = {"$s0", "$s1", "$s2", "$s3", "$s4", "$s5", "$s6", "$s7"};
static const char *const arguments[] = {"$a0", "$a1", "$a2", "$a3"};

typedef struct
{
    int first, last;          // 当前函数内第一次定义到最后一次读取的指令位置
    int crossesCall;          // 跨 jal 的临时量使用原来的栈槽
    const char *reg;
} Interval;

typedef struct
{
    const char *reg;          // 整个函数内固定绑定的寄存器，NULL 表示内存对象
    long long score;
    long long invariant;       // 循环中重复取地址或读取全局标量的预计收益
    int written;               // 可写的全局标量在叶函数退出时要写回内存
    const char *base;          // 数组实体缓存的是地址，不能和标量寄存器混用
} Allocation;

typedef struct
{
    FILE *out;
    const IrProgram *program;
    int function, frame;
    Allocation *objects;
    Interval *temps;
    int saveCount, leaf, frameless, shortBranch;
    int outgoing;             // 本函数所有调用共享的最大实参区，位于 $fp 下方
    int flushGlobals;         // 有全局写回时，所有 return 必须经过统一出口
    int pending;              // 连续逆序 ARG 中尚待翻译的个数
} MipsWriter;

/* 函数内的编号从 1 开始。STORE 的第三个字段使用临时地址，必须延长其区间。
 * 上一次 CALL 出现在定义和使用之间时，不能指望 $t 寄存器跨调用保持。 */
static void touch(MipsWriter *w, IrOperand x, int i, int call, int weight)
{
    if (x.kind == IR_TEMP && w->temps)
    {
        Interval *t = &w->temps[x.value / 4];
        if (!t->first) t->first = i;
        if (t->first < call && call < i) t->crossesCall = 1;
        t->last = i;
    }
    else if (x.kind == IR_OBJECT && w->objects)
    {
        const IrObject *o = &w->program->objects[x.value];
        // 数组实体需要真实的连续内存，数组形参的指针槽可以分配寄存器。
        if (!o->isGlobal && !o->isArray) w->objects[x.value].score += weight;
    }
}

/* 用后向跳转识别循环区间。循环中的一次静态访问按八次计，
 * 先把高分局部槽绑定到跨基本块的寄存器，再线性扫描临时量区间。
 * 叶函数可借用部分 $t 寄存器保存局部槽，免去成对的保存和恢复。 */
static void allocateRegisters(MipsWriter *w, const IrQuad *code)
{
    int end = 1;
    while (code[end].op != IR_FUNC_END) end++;
    w->shortBranch = end < 1000; // 每个 IR 展开少于 32 条基本指令，保守限制短分支范围
    w->leaf = 1;
    w->flushGlobals = 0;
    w->outgoing = 0;
    w->saveCount = w->pending = 0;
    size_t words = (size_t)w->frame / 4;
    w->temps = words <= 2000000 ? calloc(words, sizeof(Interval)) : NULL;
    w->objects = calloc(w->program->objectCount, sizeof(Allocation));
    int *marks = calloc(w->program->capacity, sizeof(int));
    int *loops = calloc((size_t)end + 1, sizeof(int));
    if (marks && loops)
    {
        for (int i = 1; i < end; i++)
        {
            IrQuad q = code[i];
            if (q.op == IR_MARK) marks[q.result.value] = i;
            else if (q.result.kind == IR_LABEL && marks[q.result.value])
            {
                loops[marks[q.result.value]]++;
                loops[i + 1]--;
            }
        }
    }
    int depth = 0, call = 0, usesIo = 0;
    for (int i = 1; i < end; i++)
    {
        IrQuad q = code[i];
        if (loops) depth += loops[i];
        int weight = depth > 1 ? 64 : depth ? 8 : 1;
        if (q.op >= IR_READ_INT && q.op <= IR_PRINT_STRING) usesIo = 1;
        if (w->objects)
        {
            if (q.op == IR_STORE && q.result.kind == IR_OBJECT)
                w->objects[q.result.value].written = 1;
            if (depth && q.arg1.kind == IR_OBJECT)
            {
                const IrObject *obj = &w->program->objects[q.arg1.value];
                if ((q.op == IR_ADDR && obj->isArray) ||
                    (q.op == IR_LOAD && obj->isGlobal && !obj->isArray))
                    w->objects[q.arg1.value].invariant += weight;
            }
        }
        touch(w, q.arg1, i, call, weight);
        touch(w, q.arg2, i, call, weight);
        touch(w, q.result, i, call, weight);
        if (q.op == IR_CALL)
        {
            w->leaf = 0;
            int count = q.arg2.value < 4 ? 4 : q.arg2.value;
            if (count <= (INT_MAX - 7) / 4 && (count + 1) / 2 * 8 > w->outgoing)
                w->outgoing = (count + 1) / 2 * 8;
            call = i;
        }
    }
    free(marks);
    free(loops);
    // 不调用其他函数也不做系统调用时，前四个形参可以直接留在原来的 $a 寄存器中。
    // PARAM 已经过死代码删除，必须读取它记录的参数序号，不能靠剩余条数推断。
    if (w->objects && w->leaf && !usesIo)
    {
        for (int i = 1; i < end && code[i].op == IR_PARAM; i++)
        {
            int index = code[i].arg1.value;
            if (index < 4) w->objects[code[i].result.value].reg = arguments[index];
        }
    }
    int reserved = 0;
    if (w->objects && w->frame <= INT_MAX - 32)
    {
        while (w->saveCount < 8)
        {
            size_t best = 0;
            int useTemp = w->function && w->leaf && reserved < 3;
            long long threshold = w->function && !useTemp ? 2 : 0;
            for (size_t j = 1; j < w->program->objectCount; j++)
            {
                if (!w->objects[j].reg && w->objects[j].score > threshold)
                {
                    best = j;
                    threshold = w->objects[j].score;
                }
            }
            if (!best) break;
            w->objects[best].reg = useTemp ? pool[reserved++] : saved[w->saveCount++];
        }
    }
    // 局部变量优先。用剩下的寄存器把不变的基址和叶函数中的全局标量读取移到函数入口。
    // 无调用且无 syscall 的函数还可以借用不对应活跃形参的 $a 寄存器。
    if (w->objects && w->temps && w->frame <= INT_MAX - 32)
    {
        int freeArg = w->leaf && !usesIo ? 0 : 4;
        for (int i = 1; i < end && code[i].op == IR_PARAM; i++)
            if (code[i].arg1.value >= freeArg) freeArg = code[i].arg1.value + 1;
        while (freeArg < 4 || w->saveCount < 8)
        {
            size_t best = 0;
            for (size_t j = 1; j < w->program->objectCount; j++)
            {
                const Allocation *slot = &w->objects[j];
                const IrObject *obj = &w->program->objects[j];
                if (slot->reg || slot->base || !slot->invariant) continue;
                if (!obj->isArray && !w->leaf) continue;
                if (slot->invariant > w->objects[best].invariant) best = j;
            }
            if (!best) break;
            const char *reg = freeArg < 4 ? arguments[freeArg++] : saved[w->saveCount++];
            if (w->program->objects[best].isArray) w->objects[best].base = reg;
            else
            {
                w->objects[best].reg = reg;
                if (w->objects[best].written) w->flushGlobals = 1;
            }
        }
    }
    // 不改变对象和临时槽的偏移。保存用到的 $s 所需的空间追加在帧尾。
    if (w->function) w->frame += (w->saveCount + 1) / 2 * 8;
    w->frameless = w->leaf && (!w->function || !w->saveCount) && w->temps && w->objects;
    int busy[6] = {0};
    for (int i = 1; i < end; i++)
    {
        IrQuad q = code[i];
        IrOperand x = q.op == IR_STORE || q.op == IR_PARAM ? q.result : q.arg1;
        if (x.kind == IR_OBJECT && !w->program->objects[x.value].isGlobal &&
            (!w->objects || !w->objects[x.value].reg)) w->frameless = 0;
        if (q.op == IR_PARAM && q.arg1.value >= 4) w->frameless = 0;
        if (q.result.kind != IR_TEMP || q.op == IR_STORE || !w->temps) continue;
        Interval *t = &w->temps[q.result.value / 4];
        if (t->first != i) continue; // 原地截断沿用同一寄存器
        if (q.op == IR_ADDR && w->objects && w->objects[q.arg1.value].base)
        {
            t->reg = w->objects[q.arg1.value].base;
            continue;
        }
        // 返回值下一条就消费完时直接用 $v0，避免先复制到 $t 再交给使用者。
        if ((q.op == IR_CALL || q.op == IR_READ_INT || q.op == IR_READ_CHAR) &&
            t->last == i + 1)
        {
            IrOpcode use = code[i + 1].op;
            if (use == IR_STORE || use == IR_RETURN || use == IR_ARG ||
                use == IR_PRINT_INT || use == IR_PRINT_CHAR || use == IR_PRINT_STRING)
            {
                t->reg = "$v0";
                continue;
            }
        }
        // 直到最后一次读取前，若源槽不被重写，可让临时量直接引用它的寄存器。
        // 限制在同一段直线代码内，并排除原地截断和跨调用情形。
        if (q.op == IR_LOAD && q.arg1.kind == IR_OBJECT && w->objects &&
            w->objects[q.arg1.value].reg && !t->crossesCall && t->last - i <= 64)
        {
            int safe = 1;
            for (int k = i + 1; k <= t->last; k++)
            {
                IrQuad next = code[k];
                if (next.op == IR_MARK || next.op == IR_JUMP || next.op == IR_CALL ||
                    (next.op == IR_STORE && next.result.kind == IR_OBJECT &&
                     next.result.value == q.arg1.value) ||
                    (next.op != IR_STORE && next.result.kind == IR_TEMP &&
                     next.result.value == q.result.value))
                {
                    safe = 0;
                    break;
                }
            }
            if (safe)
            {
                t->reg = w->objects[q.arg1.value].reg;
                continue;
            }
        }
        for (int j = reserved; !t->crossesCall && j < 6; j++)
        {
            if (busy[j] < i)
            {
                t->reg = pool[j];
                busy[j] = t->last;
                break;
            }
        }
        if (!t->reg) w->frameless = 0;
    }
}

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
    if (writer->program->optimized) allocateRegisters(writer, quad);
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
    // 无需访存的叶函数可完全省略栈帧。
    if (writer->frameless) return;
    adjustStack(out, -writer->frame);
    if (writer->function != 0)
    {
        // 普通函数需要返回调用处，所以在更新 $fp 前先保存调用者的 $fp 和返回地址 $ra。
        // 递归和嵌套调用各有自己的返回地址及帧指针。
        fputs("    sw $fp, 0($sp)\n", out);
        if (!writer->leaf) fputs("    sw $ra, 4($sp)\n", out);
        for (int i = 0; i < writer->saveCount; i++)
            stackAccess(out, "sw", saved[i], "$sp", writer->frame - 4 * (i + 1));
    }
    fputs("    move $fp, $sp\n", out);
    // 调用期间复用同一片参数区。函数返回前 move $sp,$fp 一并回收。
    adjustStack(out, -writer->outgoing);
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
        // 只缓存不再调用其他函数的叶函数中的全局标量。SysY 标量不可取址，
        // 不会被数组间接改写。恢复 $s 寄存器之前，把当前值交还给调用者。
        if (writer->flushGlobals)
        {
            for (size_t id = 1; id < writer->program->objectCount; id++)
            {
                const IrObject *obj = &writer->program->objects[id];
                const Allocation *slot = &writer->objects[id];
                if (obj->isGlobal && slot->written && slot->reg)
                    objectAccess(writer, obj->width == 4 ? "sw" : "sb", slot->reg,
                                 (IrOperand){IR_OBJECT, (int)id});
            }
        }
        if (!writer->frameless)
        {
            for (int i = 0; i < writer->saveCount; i++)
                stackAccess(out, "lw", saved[i], "$fp", writer->frame - 4 * (i + 1));
            fputs("    move $sp, $fp\n    lw $fp, 0($sp)\n", out);
            if (!writer->leaf) fputs("    lw $ra, 4($sp)\n", out);
            adjustStack(out, writer->frame);
        }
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

/* 查询寄存器绑定，未分配的值走原始帧槽。所有调用点都保留 $t0..$t2
 * 作为短期工作区，避免取第二个操作数时覆盖第一个。 */
static const char *binding(const MipsWriter *w, IrOperand x)
{
    if (x.kind == IR_TEMP && w->temps) return w->temps[x.value / 4].reg;
    if (x.kind == IR_OBJECT && w->objects) return w->objects[x.value].reg;
    return NULL;
}

static void copyReg(FILE *out, const char *dst, const char *src)
{
    if (strcmp(dst, src)) fprintf(out, "    move %s, %s\n", dst, src);
}

// 当指令允许任意源寄存器时，直接引用已有寄存器或 $zero。
static const char *sourceReg(const MipsWriter *w, IrOperand x, const char *scratch)
{
    const char *reg = binding(w, x);
    if (reg) return reg;
    if (x.kind == IR_IMMEDIATE && !x.value) return "$zero";
    loadValue(w->out, scratch, x);
    return scratch;
}

// syscall、形参和返回值约定了目标寄存器。未分配时直接加载到目标。
static void loadInto(const MipsWriter *w, const char *dst, IrOperand x)
{
    const char *reg = binding(w, x);
    if (reg) copyReg(w->out, dst, reg);
    else loadValue(w->out, dst, x);
}

static void finishValue(const MipsWriter *w, IrOperand dest, const char *reg)
{
    if (dest.kind == IR_NONE) return; // 读入或函数调用仍然执行，但返回值已死
    const char *target = binding(w, dest);
    if (target) copyReg(w->out, target, reg);
    else saveTemporary(w->out, reg, dest);
}

static int fits16(long long n)
{
    return n >= -32768 && n <= 32767;
}

/* 非二次幂常量除法。令 d=|除数|，k=floor(log2(d))，M=ceil(2^(32+k)/d)。
 * 对 32 位有符号 x，倒数近似造成的误差小于 1/d。M 有 32 位且最高位为 1，
 * mult 使用有符号的 M-2^32，取高字后加回 x，再右移 k 位并修正负数舍入。
 * $t1、$t2 仅用作工作寄存器，最后一步之前保留原被除数供余数计算。 */
static void divideConstant(FILE *out, const char *dst, const char *x, int divisor, int remainder)
{
    unsigned d = divisor < 0 ? 0u - (unsigned)divisor : (unsigned)divisor;
    int k = 0;
    for (unsigned v = d; v > 1; v >>= 1) k++;
    long long m = ((1LL << (32 + k)) + d - 1) / d;
    fprintf(out, "    li $t1, %d\n    mult %s, $t1\n    mfhi $t2\n"
                 "    addu $t2, $t2, %s\n    sra $t2, $t2, %d\n"
                 "    srl $t1, %s, 31\n", (int)(m - (1LL << 32)), x, x, k, x);
    if (remainder)
    {
        // x % (-d) 与 x % d 相同，使用正除数还原余数。
        fprintf(out, "    addu $t2, $t2, $t1\n    li $t1, %u\n    mult $t2, $t1\n"
                     "    mflo $t2\n    subu %s, %s, $t2\n", d, dst, x);
    }
    else
    {
        fprintf(out, "    addu %s, $t2, $t1\n", dst);
        if (divisor < 0) fprintf(out, "    subu %s, $zero, %s\n", dst, dst);
    }
}

/* 把运算直接写进结果寄存器。立即数加减、常量索引和二的幂乘法
 * 分别可用 addiu、字节偏移、sll，负数除法不能简单用右移代替。 */
static void fastBinary(const MipsWriter *w, const IrQuad *q, const char *dst)
{
    FILE *out = w->out;
    const char *a = sourceReg(w, q->arg1, "$t0");
    if (q->arg2.kind == IR_IMMEDIATE)
    {
        int n = q->arg2.value;
        long long delta = q->op == IR_SUB ? -(long long)n :
                          q->op == IR_INDEX_WORD ? 4LL * n : n;
        if ((q->op == IR_ADD || q->op == IR_SUB || q->op == IR_INDEX_WORD ||
             q->op == IR_INDEX_BYTE) && fits16(delta))
        {
            fprintf(out, "    addiu %s, %s, %d\n", dst, a, (int)delta);
            return;
        }
        if ((q->op == IR_LT || q->op == IR_GE) && fits16(n))
        {
            fprintf(out, "    slti %s, %s, %d\n", dst, a, n);
            if (q->op == IR_GE) fprintf(out, "    xori %s, %s, 1\n", dst, dst);
            return;
        }
        if ((q->op == IR_DIV || q->op == IR_MOD) && n > 1 && !(n & (n - 1)))
        {
            // x / 2^k 向零取整。仅当 x 为负时先加 2^k-1，避免算术右移向下取整。
            int shift = 0;
            while ((n >>= 1)) shift++;
            fprintf(out, "    sra $t2, %s, 31\n    srl $t2, $t2, %d\n"
                         "    addu $t2, %s, $t2\n    sra $t2, $t2, %d\n",
                    a, 32 - shift, a, shift);
            if (q->op == IR_DIV) copyReg(out, dst, "$t2");
            else
            {
                // 用 x - 商 * 2^k 恢复带符号余数。最后一步才覆盖可能装有 x 的 dst。
                fprintf(out, "    sll $t2, $t2, %d\n    subu %s, %s, $t2\n", shift, dst, a);
            }
            return;
        }
        unsigned magnitude = n < 0 ? 0u - (unsigned)n : (unsigned)n;
        if ((q->op == IR_DIV || q->op == IR_MOD) && magnitude > 1 &&
            (magnitude & (magnitude - 1)))
        {
            divideConstant(out, dst, a, n, q->op == IR_MOD);
            return;
        }
        if (q->op == IR_MUL && n > 0 && !(n & (n - 1)))
        {
            int shift = 0;
            while ((n >>= 1)) shift++;
            fprintf(out, "    sll %s, %s, %d\n", dst, a, shift);
            return;
        }
    }
    const char *b = sourceReg(w, q->arg2, "$t1");
    switch (q->op)
    {
        case IR_INDEX_WORD:
            fprintf(out, "    sll $t1, %s, 2\n    addu %s, %s, $t1\n", b, dst, a);
            break;
        case IR_INDEX_BYTE: case IR_ADD:
            fprintf(out, "    addu %s, %s, %s\n", dst, a, b);
            break;
        case IR_SUB:
            fprintf(out, "    subu %s, %s, %s\n", dst, a, b);
            break;
        case IR_MUL: case IR_DIV: case IR_MOD:
            fprintf(out, "    %s %s, %s\n    %s %s\n", q->op == IR_MUL ? "mult" : "div",
                    a, b, q->op == IR_MOD ? "mfhi" : "mflo", dst);
            break;
        case IR_EQ: case IR_NE:
            fprintf(out, "    xor %s, %s, %s\n", dst, a, b);
            fprintf(out, q->op == IR_EQ ? "    sltiu %s, %s, 1\n" :
                                          "    sltu %s, $zero, %s\n", dst, dst);
            break;
        default:
        {
            int reverse = q->op == IR_GT || q->op == IR_LE;
            fprintf(out, "    slt %s, %s, %s\n", dst, reverse ? b : a, reverse ? a : b);
            if (q->op == IR_LE || q->op == IR_GE)
                fprintf(out, "    xori %s, %s, 1\n", dst, dst);
        }
    }
}

/* 有绑定的局部标量直接写寄存器。数组元素用指针间接访问，
 * 真实内存中的字节用 sb 截断，寄存器中的字节显式用 andi 截断。 */
static void storeObject(const MipsWriter *w, IrOperand x, int width, const char *src)
{
    const char *reg = binding(w, x);
    if (x.kind == IR_OBJECT && reg)
    {
        if (width == 1) fprintf(w->out, "    andi %s, %s, 255\n", reg, src);
        else copyReg(w->out, reg, src);
    }
    else if (reg)
        fprintf(w->out, "    %s %s, 0(%s)\n", width == 1 ? "sb" : "sw", src, reg);
    else
        objectAccess(w, width == 1 ? "sb" : "sw", src, x);
}

/* 优化路径处理依赖分配结果的四元式。返回 0 表示复用原来的翻译，
 * 返回负值表示参数区过大，正值表示已完成翻译。 */
static int fastInstruction(MipsWriter *w, const IrQuad *q)
{
    FILE *out = w->out;
    const char *reg = binding(w, q->result);
    const char *dst = reg ? reg : "$t0";
    switch (q->op)
    {
        case IR_PARAM:
        {
            int index = q->arg1.value;
            if (index > (INT_MAX - w->frame) / 4) return -1;
            if (index >= 4) stackAccess(out, "lw", "$t0", "$fp", w->frame + index * 4);
            storeObject(w, q->result, w->program->objects[q->result.value].width,
                        index < 4 ? arguments[index] : "$t0");
            return 1;
        }
        case IR_ARG:
        {
            // ARG 已经连续逆序排列。第一次遇到 ARG 时取得总个数。
            if (!w->pending)
            {
                while (q[w->pending].op == IR_ARG) w->pending++;
                if (w->pending > (INT_MAX - 7) / 4) return -1;
            }
            int index = --w->pending;
            if (index < 4) loadInto(w, arguments[index], q->arg1);
            else stackAccess(out, "sw", sourceReg(w, q->arg1, "$t0"), "$sp", 4 * index);
            return 1;
        }
        case IR_CALL:
        {
            fprintf(out, "    jal fn_%d\n    nop\n", q->arg1.value);
            finishValue(w, q->result, "$v0");
            return 1;
        }
        case IR_RETURN:
            if (w->function && q->arg1.kind != IR_NONE) loadInto(w, "$v0", q->arg1);
            if (q[1].op != IR_FUNC_END)
            {
                // 无栈帧叶函数没有需要恢复的寄存器，可以直接返回调用者。
                if (w->function && w->frameless && !w->flushGlobals) fputs("    jr $ra\n    nop\n", out);
                else fprintf(out, "    j fn_end_%d\n    nop\n", w->function);
            }
            return 1;
        case IR_STORE:
            // 可以直接把常量装入局部寄存器，省掉中转 move。
            if (q->result.kind == IR_OBJECT && reg && q->arg1.kind == IR_IMMEDIATE)
            {
                IrOperand value = q->arg1;
                if (q->arg2.value == 1) value.value &= 255;
                loadInto(w, reg, value);
            }
            else storeObject(w, q->result, q->arg2.value, sourceReg(w, q->arg1, "$t0"));
            return 1;
        case IR_LOAD:
        {
            const char *src = binding(w, q->arg1);
            const char *op = q->arg2.value == 1 ? "lbu" : "lw";
            if (!src) objectAccess(w, op, dst, q->arg1);
            else if (q->arg1.kind == IR_OBJECT) copyReg(out, dst, src);
            else fprintf(out, "    %s %s, 0(%s)\n", op, dst, src);
            break;
        }
        case IR_MOVE: loadInto(w, dst, q->arg1); break;
        case IR_ADDR:
            if (w->objects && w->objects[q->arg1.value].base)
                copyReg(out, dst, w->objects[q->arg1.value].base);
            else loadAddress(w, dst, q->arg1);
            break;
        case IR_TRUNC_CHAR:
            fprintf(out, "    andi %s, %s, 255\n", dst, sourceReg(w, q->arg1, "$t0"));
            break;
        case IR_INDEX_WORD: case IR_INDEX_BYTE:
        case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
        case IR_EQ: case IR_NE: case IR_LT: case IR_LE: case IR_GT: case IR_GE:
            fastBinary(w, q, dst);
            break;
        case IR_BRANCH_EQ: case IR_BRANCH_NE:
            if (w->shortBranch)
            {
                const char *a = sourceReg(w, q->arg1, "$t0");
                const char *b = sourceReg(w, q->arg2, "$t1");
                fprintf(out, "    %s %s, %s, L%d\n    nop\n",
                        q->op == IR_BRANCH_EQ ? "beq" : "bne", a, b, q->result.value);
                return 1;
            }
            return 0;
        default: return 0;
    }
    if (!reg) saveTemporary(out, dst, q->result);
    return 1;
}

/*
 * 把 quad 指定的读写转换成 MARS syscall，汇编写到 out。serial 用来生成唯一的字符串读取标签。
 * 打印参数放到 $a0，服务号放到 $v0。读取整数或字符的结果从 $v0 写回临时槽。
 * 读字符串同时传入缓冲区地址和长度，长度小于等于 1 的情况先单独处理。
 */
static void writeIo(const MipsWriter *writer, const IrQuad *quad, int serial)
{
    FILE *out = writer->out;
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
            finishValue(writer, quad->result, "$v0");
            break;
        case IR_READ_STRING:
            loadInto(writer, "$a1", quad->arg2);
            // 非正长度跳过，长度为 1 时只写终止零字节，均不读取输入。
            fprintf(out, "    blez $a1, read_end_%d\n    nop\n", serial);
            loadInto(writer, "$a0", quad->arg1);
            fprintf(out, "    addiu $t0, $a1, -1\n    bne $t0, $zero, read_input_%d\n"
                         "    nop\n    sb $zero, 0($a0)\n    j read_end_%d\n    nop\n"
                         "read_input_%d:\n    li $v0, 8\n    syscall\nread_end_%d:\n",
                    serial, serial, serial, serial);
            break;
        case IR_PRINT_INT:
        case IR_PRINT_CHAR:
        case IR_PRINT_STRING:
            loadInto(writer, "$a0", quad->arg1);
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
    if (writer->program->optimized && quad->op != IR_FUNC_BEGIN && quad->op != IR_FUNC_END)
    {
        int status = fastInstruction(writer, quad);
        if (status) return status > 0;
    }
    switch (quad->op)
    {
        case IR_FUNC_BEGIN:
            beginFunction(writer, quad);
            // 栈帧和保存区已就绪。局部数组地址依赖新 $fp，必须在这里取。
            if (writer->objects)
            {
                for (size_t id = 1; id < writer->program->objectCount; id++)
                {
                    const Allocation *slot = &writer->objects[id];
                    const IrObject *obj = &writer->program->objects[id];
                    IrOperand x = {IR_OBJECT, (int)id};
                    if (slot->base) loadAddress(writer, slot->base, x);
                    else if (obj->isGlobal && slot->reg)
                        objectAccess(writer, obj->width == 4 ? "lw" : "lbu", slot->reg, x);
                }
            }
            break;
        case IR_FUNC_END:
            endFunction(writer);
            free(writer->objects);
            free(writer->temps);
            writer->objects = NULL;
            writer->temps = NULL;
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
            loadInto(writer, "$t0", quad->arg1);
            loadInto(writer, "$t1", quad->arg2);
            // 短分支只跳过紧邻的 j，因此目标即使超过分支位移范围也可达。
            fprintf(out, "    %s $t0, $t1, branch_skip_%d\n    nop\n"
                         "    j L%d\n    nop\nbranch_skip_%d:\n",
                    quad->op == IR_BRANCH_EQ ? "bne" : "beq", serial,
                    quad->result.value, serial);
            break;
        case IR_READ_INT: case IR_READ_CHAR: case IR_READ_STRING:
        case IR_PRINT_INT: case IR_PRINT_CHAR: case IR_PRINT_STRING:
            writeIo(writer, quad, serial);
            break;
        default:
            return 0;
    }
    return 1;
}

/* 比较只用于下一条零值分支时，消掉布尔值的构造。
 * x >= y 为假等价于 x < y 为真，交换跳转方向即可复用 slt 的结果。 */
static int compareBranch(const MipsWriter *w, const IrQuad *q, int position, int back)
{
    if (!w->temps || !w->shortBranch || q->op < IR_EQ || q->op > IR_GE) return 0;
    const IrQuad *jump = q + 1;
    if ((jump->op != IR_BRANCH_EQ && jump->op != IR_BRANCH_NE) ||
        jump->arg1.kind != IR_TEMP || jump->arg1.value != q->result.value ||
        jump->arg2.kind != IR_IMMEDIATE || jump->arg2.value != 0 ||
        w->temps[q->result.value / 4].last != position + 1) return 0;
    int positive = jump->op == IR_BRANCH_NE;
    const char *a = sourceReg(w, q->arg1, "$t0");
    const char *b;
    int equal;
    if (q->op == IR_EQ || q->op == IR_NE)
    {
        b = sourceReg(w, q->arg2, "$t1");
        equal = (q->op == IR_EQ) == positive;
    }
    else
    {
        int reverse = q->op == IR_GT || q->op == IR_LE;
        long long limit = (long long)q->arg2.value + reverse;
        if (q->arg2.kind == IR_IMMEDIATE && fits16(limit))
        {
            // x <= c 可改写成 x < c+1，x > c 相应反转。
            fprintf(w->out, "    slti $t2, %s, %d\n", a, (int)limit);
            equal = (q->op == IR_GE || q->op == IR_GT) == positive;
        }
        else
        {
            b = sourceReg(w, q->arg2, "$t1");
            fprintf(w->out, "    slt $t2, %s, %s\n", reverse ? b : a, reverse ? a : b);
            equal = (q->op == IR_GE || q->op == IR_LE) == positive;
        }
        a = "$t2";
        b = "$zero";
    }
    // 尾部副本在条件成立时回到循环体，原入口则在失败时跳出。
    if (back) equal = !equal;
    fprintf(w->out, "    %s %s, %s, %s%d\n    nop\n", equal ? "beq" : "bne",
            a, b, back ? "loop_body_" : "L", back ? back - 1 : jump->result.value);
    return 1;
}

/* 为形如 “头标签、直线条件、失败跳出、循环体、回跳、出口标签” 的循环
 * 建立后端计划。保留首次判断和 continue 的原入口，正常回边直接判断并跳往循环体。
 * 只复制无副作用的条件前缀，短路右侧、函数调用、I/O 均留在原处。 */
typedef struct
{
    int head, compare;
    int bodyLabel, factor, tail;
} LoopPlan;

static int calculation(IrOpcode op)
{
    return op == IR_LOAD || op == IR_ADDR || op == IR_MOVE ||
           op == IR_INDEX_WORD || op == IR_INDEX_BYTE || (op >= IR_ADD && op <= IR_GE);
}

static int unrollFactor(const MipsWriter *w, const IrQuad *code, int tail, LoopPlan plan);

static void planLoops(const MipsWriter *w, const IrQuad *code, LoopPlan *plan)
{
    if (!w->shortBranch || !w->temps || !plan) return;
    int budget = 999;
    for (int i = 1; code[i].op != IR_FUNC_END; i++) budget--;
    for (int i = 1; code[i].op != IR_FUNC_END; i++)
    {
        if (code[i].op != IR_JUMP || code[i + 1].op != IR_MARK) continue;
        int head = i - 1;
        while (head > 0 && (code[head].op != IR_MARK ||
                            code[head].result.value != code[i].result.value)) head--;
        if (!head) continue;
        int j = head + 1;
        while (j < i && calculation(code[j].op)) j++;
        if (j <= head + 1 || j >= i || j - head > 12) continue;
        const IrQuad *cmp = &code[j - 1], *br = &code[j];
        if (cmp->op < IR_EQ || cmp->op > IR_GE ||
            (br->op != IR_BRANCH_EQ && br->op != IR_BRANCH_NE) ||
            br->result.value != code[i + 1].result.value ||
            br->arg1.kind != IR_TEMP || br->arg1.value != cmp->result.value ||
            br->arg2.kind != IR_IMMEDIATE || br->arg2.value ||
            w->temps[cmp->result.value / 4].last != j) continue;
        // 把复制的条件和展开的循环体计入短分支上限，防止长函数跳转超出范围。
        if (j - head > budget) continue;
        budget -= j - head;
        plan[i].head = head;
        plan[i].compare = j - 1;
        int factor = unrollFactor(w, code, i, plan[i]);
        int extra = (factor - 1) * (i - j - 1);
        plan[i].factor = extra <= budget ? factor : 1;
        if (extra <= budget) budget -= extra;
        plan[j + 1].tail = i;
        plan[j + 1].bodyLabel = code[head].result.value + 1;
    }
}

/* 只有迭代次数已知、步长为一、无其他入口和出口的短循环才能成组展开。
 * i 必须是局部 int，且循环体中只有末尾的 i=i+1 会改变它。
 * 因子整除次数才能省掉余数循环，否则维持一次一轮。 */
static int unrollFactor(const MipsWriter *w, const IrQuad *code, int tail, LoopPlan plan)
{
    int head = plan.head, body = plan.compare + 2;
    if (plan.compare != head + 2 || tail - body < 3 || tail - body > 24) return 1;
    const IrQuad *init = &code[head - 1], *read = &code[head + 1], *cmp = &code[head + 2];
    if (init->op != IR_STORE || init->result.kind != IR_OBJECT ||
        init->arg1.kind != IR_IMMEDIATE || init->arg2.value != 4 ||
        read->op != IR_LOAD || read->arg1.kind != IR_OBJECT ||
        read->arg1.value != init->result.value || cmp->op != IR_LT ||
        cmp->arg1.kind != IR_TEMP || cmp->arg1.value != read->result.value ||
        cmp->arg2.kind != IR_IMMEDIATE || code[head + 3].op != IR_BRANCH_EQ) return 1;
    int id = init->result.value;
    const IrObject *obj = &w->program->objects[id];
    if (obj->isGlobal || obj->isArray || obj->isArrayParameter || obj->width != 4) return 1;
    const IrQuad *load = &code[tail - 3], *step = load + 1, *store = load + 2;
    if (load->op != IR_LOAD || load->arg1.kind != IR_OBJECT || load->arg1.value != id ||
        step->op != IR_ADD || step->arg1.kind != IR_TEMP ||
        step->arg1.value != load->result.value || step->arg2.kind != IR_IMMEDIATE ||
        step->arg2.value != 1 || store->op != IR_STORE || store->result.kind != IR_OBJECT ||
        store->result.value != id || store->arg1.kind != IR_TEMP ||
        store->arg1.value != step->result.value) return 1;
    for (int j = body; j < tail - 3; j++)
    {
        if (code[j].op == IR_STORE)
        {
            if (code[j].result.kind == IR_OBJECT && code[j].result.value == id) return 1;
        }
        else if (!calculation(code[j].op)) return 1;
    }
    for (int j = 1; code[j].op != IR_FUNC_END; j++)
        if (j != head && j != tail && code[j].result.kind == IR_LABEL &&
            code[j].result.value == code[head].result.value) return 1;
    long long trips = (long long)cmp->arg2.value - init->arg1.value;
    if (trips <= 0) return 1;
    for (int factor = 8; factor >= 2; factor--)
        if (trips % factor == 0 && factor * (tail - body) <= 64) return factor;
    return 1;
}

/* 结果的唯一剩余用途是紧接着写入局部 int 寄存器时，直接写到最终目的地。
 * 若计算结果在 STORE 之后还有用途，必须继续保留自己的寄存器或栈槽。 */
static int combineStore(const MipsWriter *w, const IrQuad *q, int position)
{
    if (!w->temps || q->result.kind != IR_TEMP || q->op < IR_ADD || q->op > IR_GE ||
        q->op == IR_TRUNC_CHAR || q[1].op != IR_STORE || q[1].arg2.value != 4 ||
        q[1].result.kind != IR_OBJECT || q[1].arg1.kind != IR_TEMP ||
        q[1].arg1.value != q->result.value ||
        w->temps[q->result.value / 4].last != position + 1) return 0;
    const char *target = binding(w, q[1].result);
    if (!target) return 0;
    fastBinary(w, q, target);
    return 1;
}

/* 单次使用的常量下标直接编码为访存偏移。例如 a[3] 可用 lw dst,12(base)。
 * 只有数组基址或计算地址的最后一次使用才可折叠，保留后续还要用到的地址。 */
static int foldAddress(const MipsWriter *w, const IrQuad *q, int position)
{
    if (!w->temps || (q->op != IR_INDEX_WORD && q->op != IR_INDEX_BYTE && q->op != IR_ADDR)
        || w->temps[q->result.value / 4].last != position + 1) return 0;
    const IrQuad *use = q + 1;
    if (use->op != IR_LOAD && use->op != IR_STORE) return 0;
    IrOperand addr = use->op == IR_LOAD ? use->arg1 : use->result;
    if (addr.kind != IR_TEMP || addr.value != q->result.value) return 0;
    const char *base;
    long long offset;
    if (q->op == IR_ADDR)
    {
        const IrObject *obj = &w->program->objects[q->arg1.value];
        if (obj->isGlobal || !fits16(obj->offset)) return 0;
        base = "$fp";
        offset = obj->offset;
    }
    else
    {
        if (q->arg2.kind != IR_IMMEDIATE) return 0;
        offset = (q->op == IR_INDEX_WORD ? 4LL : 1LL) * q->arg2.value;
        if (!fits16(offset)) return 0;
        base = sourceReg(w, q->arg1, "$t2");
    }
    if (use->op == IR_LOAD)
    {
        const char *dst = binding(w, use->result);
        stackAccess(w->out, use->arg2.value == 1 ? "lbu" : "lw", dst ? dst : "$t0",
                    base, (int)offset);
        if (!dst) saveTemporary(w->out, "$t0", use->result);
    }
    else
    {
        const char *src = sourceReg(w, use->arg1, "$t0");
        stackAccess(w->out, use->arg2.value == 1 ? "sb" : "sw", src, base, (int)offset);
    }
    return 1;
}

/* 向前查找同一段直线代码中的临时量定义。这里只匹配短循环，遇到
 * 无法还原的操作数就退出匹配，不根据临时编号猜测它对应的变量。 */
static const IrQuad *definition(const IrQuad *start, const IrQuad *use, IrOperand value)
{
    if (value.kind != IR_TEMP) return NULL;
    while (use > start)
    {
        use--;
        if (use->op != IR_STORE && use->result.kind == IR_TEMP &&
            use->result.value == value.value) return use;
    }
    return NULL;
}

// 只接受已经驻留寄存器的 32 位局部标量，数组地址和字符截断另行处理。
static const char *scalarReg(const MipsWriter *w, IrOperand x)
{
    if (x.kind != IR_OBJECT) return NULL;
    const IrObject *o = &w->program->objects[x.value];
    if (o->isGlobal || o->isArray || o->isArrayParameter || o->width != 4) return NULL;
    return binding(w, x);
}

static const char *readScalar(const MipsWriter *w, const IrQuad *q)
{
    return q && q->op == IR_LOAD && q->arg2.value == 4 ? scalarReg(w, q->arg1) : NULL;
}

/* 计算 T(x) = x*(x-1)/2 的低 32 位。先把偶数因子除二，避免先乘再除
 * 丢掉第 33 位。x 为负奇数时算术右移正好得到 (x-1)/2。
 * 等价形式为 (x >> 1) * (x - 1 + (x & 1))，乘积只取 LO。 */
static void triangular(FILE *out, const char *x)
{
    fprintf(out, "    sra $t1, %s, 1\n    andi $t0, %s, 1\n    addiu $t0, $t0, -1\n"
                 "    addu $t0, $t0, %s\n    mult $t0, $t1\n    mflo $t0\n", x, x, x);
}

/* a[i] = value; i = i + 1; 可把首地址和起始偏移放到循环外。
 * value 限定为立即数或寄存器里的标量（包括 i 本身），只允许一次数组写入。
 * 上层已经证明循环条件为 i < limit，递增到相等时结束不会发生有符号回绕。 */
static int reduceFill(const MipsWriter *w, const IrQuad *body, const IrQuad *end,
                      const char *index, const char *limit, int constant, int label)
{
    const IrQuad *store = NULL;
    for (const IrQuad *q = body; q < end - 2; q++)
    {
        if (q->op == IR_STORE && !store) store = q;
        else if (q->op != IR_ADDR && q->op != IR_INDEX_WORD && q->op != IR_INDEX_BYTE &&
                 !(q->op == IR_LOAD && q->arg1.kind == IR_OBJECT)) return 0;
    }
    if (!store || store->result.kind != IR_TEMP) return 0;
    const IrQuad *address = definition(body, store, store->result);
    if (!address || (address->op != IR_INDEX_WORD && address->op != IR_INDEX_BYTE) ||
        readScalar(w, definition(body, address, address->arg2)) != index) return 0;
    const IrQuad *base = definition(body, address, address->arg1);
    if (!base || base->arg1.kind != IR_OBJECT ||
        (base->op != IR_ADDR && !(base->op == IR_LOAD &&
          w->program->objects[base->arg1.value].isArrayParameter))) return 0;
    const char *value = readScalar(w, definition(body, store, store->arg1));
    if (!value && store->arg1.kind != IR_IMMEDIATE) return 0;
    FILE *out = w->out;
    int stride = address->op == IR_INDEX_WORD ? 4 : 1;
    if (base->op == IR_ADDR) loadAddress(w, "$t0", base->arg1);
    else if (binding(w, base->arg1)) copyReg(out, "$t0", binding(w, base->arg1));
    else objectAccess(w, "lw", "$t0", base->arg1);
    if (constant) loadInto(w, limit, body[-2].arg2);
    if (!value) value = sourceReg(w, store->arg1, "$t1");
    if (stride == 4)
        fprintf(out, "    sll $t2, %s, 2\n    addu $t0, $t0, $t2\n", index);
    else fprintf(out, "    addu $t0, $t0, %s\n", index);
    fprintf(out, "fill_%d:\n    %s %s, 0($t0)\n    addiu $t0, $t0, %d\n"
                 "    addiu %s, %s, 1\n    bne %s, %s, fill_%d\n    nop\n",
            label, store->arg2.value == 4 ? "sw" : "sb", value, stride, index, index,
            index, limit, label);
    return 1;
}

/* 入口的 i < limit 判断已经执行。识别两条递推式
 * sum = sum + term 和 i = i + 1。两处写入必须按这个次序出现，且没有
 * 其他控制流或写操作。仅替换循环体和尾部回跳，零次迭代仍走原出口。 */
static int reduceSum(const MipsWriter *w, const IrQuad *code, int tail, LoopPlan loop)
{
    const IrQuad *head = code + loop.head, *cmp = code + loop.compare;
    const IrQuad *body = cmp + 2, *end = code + tail;
    if (cmp->op != IR_LT || cmp[1].op != IR_BRANCH_EQ || end - body < 5 ||
        end - body > 14 || end[-2].op != IR_ADD || end[-1].op != IR_STORE ||
        end[-2].arg2.kind != IR_IMMEDIATE || end[-2].arg2.value != 1 ||
        end[-1].arg2.value != 4 || definition(body, end - 1, end[-1].arg1) != end - 2)
        return 0;
    const char *index = scalarReg(w, end[-1].result);
    if (!index || readScalar(w, definition(body, end - 2, end[-2].arg1)) != index ||
        readScalar(w, definition(head, cmp, cmp->arg1)) != index) return 0;
    int constant = cmp->arg2.kind == IR_IMMEDIATE;
    const char *limit = constant ? "$t8" : readScalar(w, definition(head, cmp, cmp->arg2));
    if (!limit || limit == index) return 0;
    for (const IrQuad *j = head + 1; j < cmp; j++)
        if (!readScalar(w, j)) return 0;

    if (reduceFill(w, body, end, index, limit, constant, head->result.value)) return 1;
    const IrQuad *add = NULL;
    int indirect = 0;
    for (const IrQuad *j = body; j < end - 2; j++)
    {
        if (j->op == IR_LOAD)
        {
            if (j->arg1.kind == IR_TEMP) indirect++;
            continue;
        }
        if (j->op == IR_ADDR || j->op == IR_INDEX_WORD || j->op == IR_INDEX_BYTE) continue;
        if (j->op != IR_ADD || add || j[1].op != IR_STORE || j[1].arg2.value != 4 ||
            definition(body, j + 1, j[1].arg1) != j) return 0;
        add = j++;
    }
    if (!add) return 0;
    const char *sum = scalarReg(w, add[1].result);
    if (!sum || sum == index || sum == limit) return 0;
    IrOperand term = add->arg2;
    if (readScalar(w, definition(body, add, add->arg1)) != sum)
    {
        if (readScalar(w, definition(body, add, add->arg2)) != sum) return 0;
        term = add->arg1;
    }
    const IrQuad *value = definition(body, add, term);
    const char *factor = readScalar(w, value);
    if (factor == sum) return 0; // sum += sum 是倍增，不是固定增量
    FILE *out = w->out;
    if (indirect)
    {
        // 数组累加保留每一次读取，只把首址和下标乘法移出循环。
        if (indirect != 1 || !value || value->op != IR_LOAD) return 0;
        const IrQuad *address = definition(body, value, value->arg1);
        if (!address || (address->op != IR_INDEX_WORD && address->op != IR_INDEX_BYTE) ||
            readScalar(w, definition(body, address, address->arg2)) != index) return 0;
        const IrQuad *base = definition(body, address, address->arg1);
        if (!base || base->arg1.kind != IR_OBJECT ||
            (base->op != IR_ADDR && !(base->op == IR_LOAD &&
              w->program->objects[base->arg1.value].isArrayParameter))) return 0;
        int stride = address->op == IR_INDEX_WORD ? 4 : 1;
        if (base->op == IR_ADDR) loadAddress(w, "$t0", base->arg1);
        else if (binding(w, base->arg1)) copyReg(out, "$t0", binding(w, base->arg1));
        else objectAccess(w, "lw", "$t0", base->arg1);
        if (constant) loadInto(w, limit, cmp->arg2);
        // $t0 指向当前元素，$t1 指向尾后位置，循环只更新当前指针。
        if (stride == 4)
            fprintf(out, "    sll $t1, %s, 2\n    addu $t1, $t0, $t1\n"
                         "    sll $t2, %s, 2\n    addu $t0, $t0, $t2\n", limit, index);
        else
            fprintf(out, "    addu $t1, $t0, %s\n    addu $t0, $t0, %s\n", limit, index);
        fprintf(out, "sum_scan_%d:\n    %s $t2, 0($t0)\n    addu %s, %s, $t2\n"
                     "    addiu $t0, $t0, %d\n    bne $t0, $t1, sum_scan_%d\n    nop\n",
                head->result.value, value->arg2.value == 4 ? "lw" : "lbu",
                sum, sum, stride, head->result.value);
    }
    else
    {
        if (!factor && term.kind != IR_IMMEDIATE) return 0;
        if (constant) loadInto(w, limit, cmp->arg2);
        if (factor == index)
        {
            // sum += i 等于 sum += T(limit) - T(i)，起点不必为零。
            triangular(out, limit);
            fprintf(out, "    addu %s, %s, $t0\n", sum, sum);
            triangular(out, index);
            fprintf(out, "    subu %s, %s, $t0\n", sum, sum);
        }
        else
        {
            // 增量不依赖两个被写变量时，可把重复加法归约为一次乘加。
            if (!factor && term.value != 1) factor = sourceReg(w, term, "$t1");
            fprintf(out, "    subu $t0, %s, %s\n", limit, index);
            if (term.kind != IR_IMMEDIATE || term.value != 1)
                fprintf(out, "    mult $t0, %s\n    mflo $t0\n", factor);
            fprintf(out, "    addu %s, %s, $t0\n", sum, sum);
        }
    }
    copyReg(out, index, limit); // 循环外仍可观察到计数器的最终值
    return 1;
}

/* 循环回边上的副本只含已经验证过的直线指令。每次展开仍按源码顺序
 * 写变量和数组，因此后一轮可以读到前一轮的结果。 */
static void loopTail(MipsWriter *w, const IrQuad *code, int tail, LoopPlan plan)
{
    int factor = plan.factor;
    for (int copy = 1; copy < factor; copy++)
        for (int j = plan.compare + 2; j < tail; j++)
        {
            if (combineStore(w, code + j, j) || foldAddress(w, code + j, j)) j++;
            else fastInstruction(w, code + j);
        }
    for (int j = plan.head + 1; j < plan.compare; j++)
        fastInstruction(w, code + j);
    compareBranch(w, code + plan.compare, plan.compare, code[plan.head].result.value + 1);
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

    size_t entry = 0;
    LoopPlan *plans = program->optimized ? calloc(program->size, sizeof(*plans)) : NULL;
    MipsWriter writer = {.out = output, .program = program};
    for (size_t i = 0; i < program->size; i++)
    {
        if (program->data[i].op == IR_FUNC_BEGIN) entry = i;
        int pos = (int)(i - entry);
        if (plans && plans[i].bodyLabel)
        {
            int tail = plans[i].tail;
            if (reduceSum(&writer, program->data + entry, tail, plans[entry + tail]))
            {
                i = entry + tail;
                continue;
            }
            fprintf(output, "loop_body_%d:\n", plans[i].bodyLabel - 1);
        }
        if (plans && plans[i].head)
        {
            loopTail(&writer, program->data + entry, pos, plans[i]);
            continue;
        }
        if (combineStore(&writer, &program->data[i], pos) ||
            foldAddress(&writer, &program->data[i], pos))
        {
            i++;
            continue;
        }
        if (compareBranch(&writer, &program->data[i], pos, 0))
        {
            i++; // 下一条条件跳转已经一起输出
            continue;
        }
        if (!writeInstruction(&writer, &program->data[i], (int)i))
        {
            free(plans);
            free(writer.objects);
            free(writer.temps);
            // 任一四元式翻译失败立即向调用者报告失败，停止生成后续汇编。
            return 0;
        }
        if (plans && i == entry) planLoops(&writer, program->data + i, plans + i);
    }
    free(plans);
    return ferror(output) == 0;
}
