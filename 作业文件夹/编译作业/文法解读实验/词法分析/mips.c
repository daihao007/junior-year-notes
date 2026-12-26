// 优化路径从 writeMips 开始。函数头先分配寄存器，再识别循环和相邻指令，最后处理单条四元式。
// w 或 writer 是编译器维护的输出状态。下面的寄存器名和栈偏移描述 MARS 执行时的位置。
#include "ir.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

// $t0..$t2 留作指令选择的工作寄存器，$t8 留给大偏移寻址。
// pool 保存短期值，$t0 到 $t2 留给生成单条指令，$t8 用来处理大偏移等特殊情况。
static const char *const pool[] = {"$t3", "$t4", "$t5", "$t6", "$t7", "$t9"};
// saved 是被调用者负责恢复的寄存器。arguments 对应前四个实参，不能随意覆盖仍在使用的形参。
static const char *const saved[] = {"$s0", "$s1", "$s2", "$s3", "$s4", "$s5", "$s6", "$s7"};
static const char *const arguments[] = {"$a0", "$a1", "$a2", "$a3"};

// Interval 描述一个临时量的生存区间。区间不重叠时可以复用同一个物理寄存器，reg 为空则使用帧槽。
typedef struct
{
    int first, last;          // 当前函数内第一次定义到最后一次读取的指令位置
    int crossesCall;          // 跨 jal 的临时量使用原来的栈槽
    const char *reg;
} Interval;

// Allocation 按对象编号 vN 索引。score 衡量标量的访问收益，invariant 单独估计缓存数组基址或全局值的收益。
typedef struct
{
    const char *reg;          // 整个函数内固定绑定的寄存器，NULL 表示内存对象
    long long score;
    long long invariant;       // 循环中重复取地址或读取全局标量的预计收益
    int written;               // 可写的全局标量在叶函数退出时要写回内存
    const char *base;          // 数组实体缓存的是地址，不能和标量寄存器混用
} Allocation;

// MipsWriter 在生成一整个函数期间共享。objects 和 temps 分别记录对象与临时量的绑定，在函数尾释放。
typedef struct
{
    FILE *out;
    const IrProgram *program;
    int function, frame;
    Allocation *objects;
    Interval *temps;
    // saveCount 决定保存多少个 $s 寄存器。leaf 表示没有普通函数调用，frameless 表示可以省去建帧。
    int saveCount, leaf, frameless, shortBranch;
    int outgoing;             // 本函数所有调用共享的最大实参区，位于 $fp 下方
    int flushGlobals;         // 有全局写回时，所有 return 必须经过统一出口
    int pending;              // 连续逆序 ARG 中尚待翻译的个数
} MipsWriter;

/* 函数内的编号从 1 开始。STORE 的第三个字段使用临时地址，必须延长其区间。
 * 上一次 CALL 出现在定义和使用之间时，不能指望 $t 寄存器跨调用保持。 */
static void touch(MipsWriter *w, IrOperand x, int i, int call, int weight)
{
    // x 为当前操作数，i 是函数内指令位置，call 是最近一次调用位置，weight 估计该处的执行频率。
    if (x.kind == IR_TEMP && w->temps)
    {
        Interval *t = &w->temps[x.value / 4];
        if (!t->first) t->first = i;
        // 例如 t12 在第 2 条产生、第 6 条使用，第 4 条调用了函数，则调用返回后不能依赖原 $t 寄存器的内容。
        if (t->first < call && call < i) t->crossesCall = 1;
        t->last = i;
    }
    // 对象按编号累计权重。临时量按区间分配，两类值使用不同的统计方式。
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
    // code 从当前 FUNC_BEGIN 开始。先找到函数尾，后面的所有区间下标均相对于这个函数头。
    int end = 1;
    while (code[end].op != IR_FUNC_END) end++;
    w->shortBranch = end < 1000; // 每个 IR 展开少于 32 条基本指令，保守限制短分支范围
    // 每个函数重新统计。先假定没有调用，遇到 CALL 后撤销这一假定。
    w->leaf = 1;
    w->flushGlobals = 0;
    w->outgoing = 0;
    w->saveCount = w->pending = 0;
    // 原始帧已给临时量留好空间。分析表过大或申请失败时，可继续从原槽读取未分配的值。
    size_t words = (size_t)w->frame / 4;
    w->temps = words <= 2000000 ? calloc(words, sizeof(Interval)) : NULL;
    w->objects = calloc(w->program->objectCount, sizeof(Allocation));
    // marks 把标签号映射到指令下标。loops 是差分数组，用两次加减标记一整段循环。
    int *marks = calloc(w->program->capacity, sizeof(int));
    int *loops = calloc((size_t)end + 1, sizeof(int));
    if (marks && loops)
    {
        for (int i = 1; i < end; i++)
        {
            IrQuad q = code[i];
            if (q.op == IR_MARK) marks[q.result.value] = i;
            // 目标已经出现在前面，说明这是一条回边。例如从 9 跳回 3，就在 3 加一、10 减一。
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
        // 对差分数组求前缀和，估计当前嵌套深度。权重 1、8、64 是静态估计，不是实际运行次数。
        if (loops) depth += loops[i];
        int weight = depth > 1 ? 64 : depth ? 8 : 1;
        // 系统调用也会占用参数寄存器，所以单独记录 I/O，即使没有 jal 也要检查。
        if (q.op >= IR_READ_INT && q.op <= IR_PRINT_STRING) usesIo = 1;
        if (w->objects)
        {
            // 记录是否有直接写入，以便决定缓存的全局变量在退出时是否需要写回。
            if (q.op == IR_STORE && q.result.kind == IR_OBJECT)
                w->objects[q.result.value].written = 1;
            // 反复取数组基址和反复读全局标量都可能节省访存，但前者缓存地址，后者缓存数据。
            if (depth && q.arg1.kind == IR_OBJECT)
            {
                const IrObject *obj = &w->program->objects[q.arg1.value];
                if ((q.op == IR_ADDR && obj->isArray) ||
                    (q.op == IR_LOAD && obj->isGlobal && !obj->isArray))
                    w->objects[q.arg1.value].invariant += weight;
            }
        }
        // 三个位置都要统计。例如 STORE 的 result 可能是临时地址，这次使用会延长它的生存区间。
        touch(w, q.arg1, i, call, weight);
        touch(w, q.arg2, i, call, weight);
        touch(w, q.result, i, call, weight);
        if (q.op == IR_CALL)
        {
            w->leaf = 0;
            // 实参区至少留四个字，按八字节对齐。不同调用复用同一块空间，只需记录最大值。
            int count = q.arg2.value < 4 ? 4 : q.arg2.value;
            if (count <= (INT_MAX - 7) / 4 && (count + 1) / 2 * 8 > w->outgoing)
                w->outgoing = (count + 1) / 2 * 8;
            // 先处理调用自身的操作数，再记录当前位置，避免把调用产生的返回值误判为跨越本次调用。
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
            // 参数序号从 0 开始。第五个以后的参数由调用者写入栈中的实参区。
            if (index < 4) w->objects[code[i].result.value].reg = arguments[index];
        }
    }
    // reserved 记录已经借给局部对象的临时寄存器个数，后面的区间分配要绕过这一段。
    int reserved = 0;
    if (w->objects && w->frame <= INT_MAX - 32)
    {
        while (w->saveCount < 8)
        {
            size_t best = 0;
            // 普通叶函数最多先借三个池中寄存器。普通函数用 $s 时要保存和恢复，所以分数必须大于 2。
            int useTemp = w->function && w->leaf && reserved < 3;
            long long threshold = w->function && !useTemp ? 2 : 0;
            for (size_t j = 1; j < w->program->objectCount; j++)
            {
                // 每轮找仍未绑定且收益最高的对象。best 为 0 表示本轮没有值得分配的候选项。
                if (!w->objects[j].reg && w->objects[j].score > threshold)
                {
                    best = j;
                    threshold = w->objects[j].score;
                }
            }
            if (!best) break;
            // 分配一个寄存器后推进对应计数。该对象在整个函数内都使用这个固定位置。
            w->objects[best].reg = useTemp ? pool[reserved++] : saved[w->saveCount++];
        }
    }
    // 局部变量优先。用剩下的寄存器把不变的基址和叶函数中的全局标量读取移到函数入口。
    // 无调用且无 syscall 的函数还可以借用不对应活跃形参的 $a 寄存器。
    if (w->objects && w->temps && w->frame <= INT_MAX - 32)
    {
        // 没有调用和 I/O 的叶函数可以借未用的 $a 寄存器。先跳过形参已经占用的编号。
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
                // 跳过已有绑定或没有循环收益的对象。非叶函数调用期间全局值可能变化，只允许缓存稳定的基址。
                if (slot->reg || slot->base || !slot->invariant) continue;
                if (!obj->isArray && !w->leaf) continue;
                if (slot->invariant > w->objects[best].invariant) best = j;
            }
            if (!best) break;
            // 优先借剩余的实参寄存器，用尽后再用需要保护的 $s 寄存器。
            const char *reg = freeArg < 4 ? arguments[freeArg++] : saved[w->saveCount++];
            if (w->program->objects[best].isArray) w->objects[best].base = reg;
            else
            {
                w->objects[best].reg = reg;
                // 一旦有缓存的全局值可能变化，提前 return 也必须经过统一的写回出口。
                if (w->objects[best].written) w->flushGlobals = 1;
            }
        }
    }
    // 不改变对象和临时槽的偏移。保存用到的 $s 所需的空间追加在帧尾。
    // 普通函数在原帧尾追加保存区，每两个寄存器占八字节，不移动之前分配的对象和临时槽。
    if (w->function) w->frame += (w->saveCount + 1) / 2 * 8;
    // 先假定符合条件的叶函数可省略栈帧，下面逐项检查是否还有必须访问的栈位置。
    w->frameless = w->leaf && (!w->function || !w->saveCount) && w->temps && w->objects;
    // busy[j] 记录池中第 j 个寄存器被占用到哪条指令。按首次定义顺序扫描并复用过期区间。
    int busy[6] = {0};
    for (int i = 1; i < end; i++)
    {
        IrQuad q = code[i];
        // STORE 和 PARAM 的目的对象位于 result。局部对象没有绑定、需要取栈上传入的形参时都必须保留帧。
        IrOperand x = q.op == IR_STORE || q.op == IR_PARAM ? q.result : q.arg1;
        if (x.kind == IR_OBJECT && !w->program->objects[x.value].isGlobal &&
            (!w->objects || !w->objects[x.value].reg)) w->frameless = 0;
        if (q.op == IR_PARAM && q.arg1.value >= 4) w->frameless = 0;
        // 只有新定义临时量时才分配寄存器。STORE 使用已有地址，不产生新的临时量。
        if (q.result.kind != IR_TEMP || q.op == IR_STORE || !w->temps) continue;
        Interval *t = &w->temps[q.result.value / 4];
        if (t->first != i) continue; // 原地截断沿用同一寄存器
        // 已经缓存过数组基址时，ADDR 的结果直接引用这个寄存器，不另外保存同一个地址。
        if (q.op == IR_ADDR && w->objects && w->objects[q.arg1.value].base)
        {
            t->reg = w->objects[q.arg1.value].base;
            continue;
        }
        // 返回值下一条就消费完时直接用 $v0，避免先复制到 $t 再交给使用者。
        // 返回值只活到下一条指令，且下一条能直接消费它时，让临时量留在 $v0。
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
            // 若读出后原对象被改写，临时量必须保留旧值。遇到标签、跳转、调用或临时量自身被覆盖，也放弃共享。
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
            // 没发现会改变该值的操作，LOAD 结果可与源对象共用寄存器，后面相同寄存器间的 move 会被省略。
            if (safe)
            {
                t->reg = w->objects[q.arg1.value].reg;
                continue;
            }
        }
        // 跳过长期借出的寄存器。跨调用的值不能依赖调用者保存的临时寄存器池。
        for (int j = reserved; !t->crossesCall && j < 6; j++)
        {
            // 只有上一个值的最后使用位置严格早于 i 才复用，避免当前指令的输入被提前覆盖。
            if (busy[j] < i)
            {
                t->reg = pool[j];
                busy[j] = t->last;
                break;
            }
        }
        // 没有可用寄存器时沿用原始栈槽，函数也就不能省略栈帧。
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
    // 在写出栈调整指令前完成分配，因为保存区大小、是否需要帧都依赖这一步。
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
    // 无帧函数只输出入口标签。其余函数先给本地帧分配空间，再为嵌套调用预留实参区。
    if (writer->frameless) return;
    adjustStack(out, -writer->frame);
    if (writer->function != 0)
    {
        // 普通函数需要返回调用处，所以在更新 $fp 前先保存调用者的 $fp 和返回地址 $ra。
        // 递归和嵌套调用各有自己的返回地址及帧指针。
        fputs("    sw $fp, 0($sp)\n", out);
        // 叶函数没有 jal 覆盖 $ra，无需保存返回地址。用到的 $s 寄存器仍需按分配顺序保存。
        if (!writer->leaf) fputs("    sw $ra, 4($sp)\n", out);
        for (int i = 0; i < writer->saveCount; i++)
            stackAccess(out, "sw", saved[i], "$sp", writer->frame - 4 * (i + 1));
    }
    fputs("    move $fp, $sp\n", out);
    // 调用期间复用同一片参数区。函数返回前 move $sp,$fp 一并回收。
    // $fp 固定指向本地帧起点，$sp 继续下移到共享实参区，局部变量的相对偏移保持不变。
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
        // 普通函数返回前先写回缓存中可能被改过的全局值，否则恢复寄存器后这些值就丢失了。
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
        // 使用与入口相同的偏移恢复 $s。将 $sp 设回 $fp 也同时回收了下面的实参区。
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
    // tN 的 N 是帧内字节偏移，vN 的 N 是对象编号。没有记录或没有分配时返回 NULL。
    if (x.kind == IR_TEMP && w->temps) return w->temps[x.value / 4].reg;
    if (x.kind == IR_OBJECT && w->objects) return w->objects[x.value].reg;
    return NULL;
}

// 仅当寄存器名不同才输出 move。例如已在 $v0 的返回值无需再复制给 $v0。
static void copyReg(FILE *out, const char *dst, const char *src)
{
    if (strcmp(dst, src)) fprintf(out, "    move %s, %s\n", dst, src);
}

// 当指令允许任意源寄存器时，直接引用已有寄存器或 $zero。
static const char *sourceReg(const MipsWriter *w, IrOperand x, const char *scratch)
{
    const char *reg = binding(w, x);
    // 已有绑定就直接作为指令源。零可以用 $zero 表示，其余未绑定的操作数才加载到调用者指定的 scratch。
    if (reg) return reg;
    if (x.kind == IR_IMMEDIATE && !x.value) return "$zero";
    loadValue(w->out, scratch, x);
    return scratch;
}

// syscall、形参和返回值约定了目标寄存器。未分配时直接加载到目标。
static void loadInto(const MipsWriter *w, const char *dst, IrOperand x)
{
    const char *reg = binding(w, x);
    // 目标寄存器由调用约定指定时，已有值复制过去，未绑定的值直接装入 dst，避免先装入中转寄存器。
    if (reg) copyReg(w->out, dst, reg);
    else loadValue(w->out, dst, x);
}

// 将调用或输入产生的 reg 交给 dest。结果无用就丢弃，有绑定就复制，剩余情况写回原帧槽。
static void finishValue(const MipsWriter *w, IrOperand dest, const char *reg)
{
    if (dest.kind == IR_NONE) return; // 读入或函数调用仍然执行，但返回值已死
    const char *target = binding(w, dest);
    if (target) copyReg(w->out, target, reg);
    else saveTemporary(w->out, reg, dest);
}

// addiu、slti 和基址寻址都要求有符号 16 位立即数。用宽类型检查，避免提前截断把越界数误判为合法。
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
    // x 是被除数寄存器，dst 接收商或余数。先在编译期算出绝对值、移位量和向上取整的倒数乘数。
    unsigned d = divisor < 0 ? 0u - (unsigned)divisor : (unsigned)divisor;
    int k = 0;
    for (unsigned v = d; v > 1; v >>= 1) k++;
    long long m = ((1LL << (32 + k)) + d - 1) / d;
    // 在目标程序中取乘积高半部得到商的估计值。逻辑右移 31 位得到符号修正量，负数时为 1。
    fprintf(out, "    li $t1, %d\n    mult %s, $t1\n    mfhi $t2\n"
                 "    addu $t2, $t2, %s\n    sra $t2, $t2, %d\n"
                 "    srl $t1, %s, 31\n", (int)(m - (1LL << 32)), x, x, k, x);
    // 余数按 x 减去截断商乘以正的 d 计算。把除数和商同时变号不改变乘积。
    if (remainder)
    {
        // x % (-d) 与 x % d 相同，使用正除数还原余数。
        fprintf(out, "    addu $t2, $t2, $t1\n    li $t1, %u\n    mult $t2, $t1\n"
                     "    mflo $t2\n    subu %s, %s, $t2\n", d, dst, x);
    }
    else
    {
        // 先得到按正除数向零截断的商，实际除数为负时再将商取反。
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
    // 右操作数是立即数时尝试减少装入常量和算术指令。成功的分支直接返回，避免重复生成通用计算。
    if (q->arg2.kind == IR_IMMEDIATE)
    {
        int n = q->arg2.value;
        // 减法改为加相反数，int 数组下标换成字节偏移。例如 a[3] 的 delta 为 12。
        long long delta = q->op == IR_SUB ? -(long long)n :
                          q->op == IR_INDEX_WORD ? 4LL * n : n;
        if ((q->op == IR_ADD || q->op == IR_SUB || q->op == IR_INDEX_WORD ||
             q->op == IR_INDEX_BYTE) && fits16(delta))
        {
            fprintf(out, "    addiu %s, %s, %d\n", dst, a, (int)delta);
            return;
        }
        // x >= n 等于对 x < n 的结果取反。slti 已产生 0 或 1，异或 1 即可翻转。
        if ((q->op == IR_LT || q->op == IR_GE) && fits16(n))
        {
            fprintf(out, "    slti %s, %s, %d\n", dst, a, n);
            if (q->op == IR_GE) fprintf(out, "    xori %s, %s, 1\n", dst, dst);
            return;
        }
        // 正整数 n 只有一个置位时是二的幂。例如 -7 除以 4，先加偏置 3 再算术右移两位，得到 -1。
        if ((q->op == IR_DIV || q->op == IR_MOD) && n > 1 && !(n & (n - 1)))
        {
            // x / 2^k 向零取整。仅当 x 为负时先加 2^k-1，避免算术右移向下取整。
            int shift = 0;
            while ((n >>= 1)) shift++;
            fprintf(out, "    sra $t2, %s, 31\n    srl $t2, $t2, %d\n"
                         "    addu $t2, %s, $t2\n    sra $t2, $t2, %d\n",
                    a, 32 - shift, a, shift);
            // 除法直接使用已修正的商。取余则用原数减去商左移后的值，以保留负余数的符号。
            if (q->op == IR_DIV) copyReg(out, dst, "$t2");
            else
            {
                // 用 x - 商 * 2^k 恢复带符号余数。最后一步才覆盖可能装有 x 的 dst。
                fprintf(out, "    sll $t2, $t2, %d\n    subu %s, %s, $t2\n", shift, dst, a);
            }
            return;
        }
        // 用无符号运算求绝对值以兼容最小负数。绝对值大于一且不是二的幂时尝试倒数乘法。
        unsigned magnitude = n < 0 ? 0u - (unsigned)n : (unsigned)n;
        if ((q->op == IR_DIV || q->op == IR_MOD) && magnitude > 1 &&
            (magnitude & (magnitude - 1)))
        {
            divideConstant(out, dst, a, n, q->op == IR_MOD);
            return;
        }
        // 乘以正的二次幂只需左移，例如乘 8 对应 sll 三位。
        if (q->op == IR_MUL && n > 0 && !(n & (n - 1)))
        {
            int shift = 0;
            while ((n >>= 1)) shift++;
            fprintf(out, "    sll %s, %s, %d\n", dst, a, shift);
            return;
        }
    }
    // 没有匹配上述规则时才取得第二个寄存器。这里也处理运行时才知道的除数和下标。
    const char *b = sourceReg(w, q->arg2, "$t1");
    switch (q->op)
    {
        // int 数组动态下标先乘四再加基址，char 数组每项一个字节，可以直接相加。
        case IR_INDEX_WORD:
            fprintf(out, "    sll $t1, %s, 2\n    addu %s, %s, $t1\n", b, dst, a);
            break;
        case IR_INDEX_BYTE: case IR_ADD:
            fprintf(out, "    addu %s, %s, %s\n", dst, a, b);
            break;
        case IR_SUB:
            fprintf(out, "    subu %s, %s, %s\n", dst, a, b);
            break;
        // 乘积低字和商从 LO 取，余数从 HI 取。目标寄存器由分配结果或外层合并规则决定。
        case IR_MUL: case IR_DIV: case IR_MOD:
            fprintf(out, "    %s %s, %s\n    %s %s\n", q->op == IR_MUL ? "mult" : "div",
                    a, b, q->op == IR_MOD ? "mfhi" : "mflo", dst);
            break;
        // 异或结果为零表示两个数相等。再把零或非零转换成规范的布尔值。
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
    // 直接对象的绑定存放数据，写 char 时用掩码模拟 sb 的截断效果。
    if (x.kind == IR_OBJECT && reg)
    {
        if (width == 1) fprintf(w->out, "    andi %s, %s, 255\n", reg, src);
        else copyReg(w->out, reg, src);
    }
    // 临时地址的绑定存放指针，应向指针指向的内存写入。没有绑定则交给通用寻址函数。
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
    // 有绑定时让计算直接写入目标寄存器。否则暂存到 $t0，在函数末尾统一写回。
    const char *dst = reg ? reg : "$t0";
    switch (q->op)
    {
        case IR_PARAM:
        {
            // index 从 0 开始。前四项从 $a0 到 $a3 接收，其余项越过当前帧，从调用者实参区读取。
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
            // 只在这组 ARG 的第一条向后数参数个数。逆序遇到三个实参时，--pending 依次产生 2、1、0。
            if (!w->pending)
            {
                while (q[w->pending].op == IR_ARG) w->pending++;
                if (w->pending > (INT_MAX - 7) / 4) return -1;
            }
            int index = --w->pending;
            // 例如第五个参数的 index 为 4，写在 16($sp)，被调函数按相同序号取回。
            if (index < 4) loadInto(w, arguments[index], q->arg1);
            else stackAccess(out, "sw", sourceReg(w, q->arg1, "$t0"), "$sp", 4 * index);
            return 1;
        }
        case IR_CALL:
        {
            // 实参区已经在函数入口预留，调用前后不再逐项调整 $sp。返回值按绑定情况分发。
            fprintf(out, "    jal fn_%d\n    nop\n", q->arg1.value);
            finishValue(w, q->result, "$v0");
            return 1;
        }
        case IR_RETURN:
            if (w->function && q->arg1.kind != IR_NONE) loadInto(w, "$v0", q->arg1);
            // 紧邻函数尾时自然进入统一出口。提前返回的普通无帧函数若无全局写回，可直接 jr。
            if (q[1].op != IR_FUNC_END)
            {
                // 无栈帧叶函数没有需要恢复的寄存器，可以直接返回调用者。
                if (w->function && w->frameless && !w->flushGlobals) fputs("    jr $ra\n    nop\n", out);
                else fprintf(out, "    j fn_end_%d\n    nop\n", w->function);
            }
            return 1;
        case IR_STORE:
            // 可以直接把常量装入局部寄存器，省掉中转 move。
            // 常数写入已有绑定的对象时，编译期先处理字节截断，再直接加载到目标寄存器。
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
            // 区分三种来源：未绑定时访问内存，对象绑定直接给出值，临时地址绑定还需再解引用一次。
            if (!src) objectAccess(w, op, dst, q->arg1);
            else if (q->arg1.kind == IR_OBJECT) copyReg(out, dst, src);
            else fprintf(out, "    %s %s, 0(%s)\n", op, dst, src);
            break;
        }
        case IR_MOVE: loadInto(w, dst, q->arg1); break;
        case IR_ADDR:
            // 数组首地址已有缓存就复用，否则根据对象的存储位置现场计算。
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
            // 较短函数直接使用条件分支。距离可能过远时返回 0，交给普通路径用反向短分支加 j 实现。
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
    // 能走到这里的分支已算出结果。只有未绑定的临时量才需要把 dst 保存到栈中。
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
            // 即使结果无人使用，读取动作也已经执行。finishValue 只决定是否保存读取结果。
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
            // 从绑定或帧槽取出打印实参，按 MARS 约定放入 $a0，之后才覆盖服务号寄存器 $v0。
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
    // 函数头尾负责建立和释放分配表，始终进入下面的通用分派。函数内部优先尝试优化翻译。
    if (writer->program->optimized && quad->op != IR_FUNC_BEGIN && quad->op != IR_FUNC_END)
    {
        int status = fastInstruction(writer, quad);
        // 正数表示已经输出，负数表示失败。只有 0 需要继续尝试普通翻译，防止同一条 IR 输出两遍。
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
                    // 在循环开始前准备缓存。数组只取首地址，全局标量按实际宽度取值。
                    if (slot->base) loadAddress(writer, slot->base, x);
                    else if (obj->isGlobal && slot->reg)
                        objectAccess(writer, obj->width == 4 ? "lw" : "lbu", slot->reg, x);
                }
            }
            break;
        case IR_FUNC_END:
            endFunction(writer);
            // 当前函数的寄存器安排到此失效。清空指针，避免下一个函数误用同偏移的临时量。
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
            // 远跳转路径仍可能在优化模式下使用，必须通过 loadInto 读取绑定，不能假设值总在栈中。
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
    // q 是比较，position 是它在当前函数内的下标。back 为零表示原出口分支，非零表示循环尾回跳。
    if (!w->temps || !w->shortBranch || q->op < IR_EQ || q->op > IR_GE) return 0;
    const IrQuad *jump = q + 1;
    // 要求下一条拿本次比较结果和零比较，而且它是最后一次使用。否则仍要为其他指令保留布尔值。
    if ((jump->op != IR_BRANCH_EQ && jump->op != IR_BRANCH_NE) ||
        jump->arg1.kind != IR_TEMP || jump->arg1.value != q->result.value ||
        jump->arg2.kind != IR_IMMEDIATE || jump->arg2.value != 0 ||
        w->temps[q->result.value / 4].last != position + 1) return 0;
    // positive 表示结果非零时跳转。合并时须同时考虑原比较和原分支是否取反。
    int positive = jump->op == IR_BRANCH_NE;
    const char *a = sourceReg(w, q->arg1, "$t0");
    const char *b;
    int equal;
    // 相等和不等可以直接比较两个源寄存器。例如 (x==y) 为假时跳转就用 bne x,y。
    if (q->op == IR_EQ || q->op == IR_NE)
    {
        b = sourceReg(w, q->arg2, "$t1");
        equal = (q->op == IR_EQ) == positive;
    }
    else
    {
        // 遇到常量上界时，把 x <= n 改写成 x < n+1。先用宽类型加一，再判断能否放入 slti。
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
            // 常量超出范围或右侧是变量时，用寄存器比较。x > y 可以交换操作数计算 y < x。
            b = sourceReg(w, q->arg2, "$t1");
            fprintf(w->out, "    slt $t2, %s, %s\n", reverse ? b : a, reverse ? a : b);
            equal = (q->op == IR_GE || q->op == IR_LE) == positive;
        }
        a = "$t2";
        b = "$zero";
    }
    // 尾部副本在条件成立时回到循环体，原入口则在失败时跳出。
    // 原入口在条件失败时退出，循环尾则要在成功时回到循环体，所以把分支方向再翻转一次。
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
    // head 和 compare 是当前函数内的循环头、比较指令下标，存放在回跳指令对应的计划中。
    int head, compare;
    // 循环体入口记录 tail 和 bodyLabel。标签号加一存放，避免与零初始化的无计划状态混淆。factor 是展开倍数。
    int bodyLabel, factor, tail;
} LoopPlan;

// 判断是否允许在循环尾重新生成这一步计算。调用、输入、写入或分支都不能当作普通条件计算复制。
static int calculation(IrOpcode op)
{
    return op == IR_LOAD || op == IR_ADDR || op == IR_MOVE ||
           op == IR_INDEX_WORD || op == IR_INDEX_BYTE || (op >= IR_ADD && op <= IR_GE);
}

static int unrollFactor(const MipsWriter *w, const IrQuad *code, int tail, LoopPlan plan);

static void planLoops(const MipsWriter *w, const IrQuad *code, LoopPlan *plan)
{
    // code 和 plan 都以当前函数头为下标 0。缺少生存区间或短分支条件时，沿用原始控制流。
    if (!w->shortBranch || !w->temps || !plan) return;
    // 先扣掉原函数体长度。新增的条件副本和展开副本共用剩余额度，控制短分支范围和代码体积。
    int budget = 999;
    for (int i = 1; code[i].op != IR_FUNC_END; i++) budget--;
    for (int i = 1; code[i].op != IR_FUNC_END; i++)
    {
        // 从循环尾反查入口。只考虑后面紧跟出口标签的 JUMP，并要求目标标签已在其前面出现。
        if (code[i].op != IR_JUMP || code[i + 1].op != IR_MARK) continue;
        int head = i - 1;
        while (head > 0 && (code[head].op != IR_MARK ||
                            code[head].result.value != code[i].result.value)) head--;
        if (!head) continue;
        // 跳过连续的计算，找到第一个控制操作。条件太长、没有比较或已经走到回跳处都不做改写。
        int j = head + 1;
        while (j < i && calculation(code[j].op)) j++;
        if (j <= head + 1 || j >= i || j - head > 12) continue;
        const IrQuad *cmp = &code[j - 1], *br = &code[j];
        // 验证比较结果仅用于随后与零比较的分支，且失败路径恰好指向循环后的出口。
        if (cmp->op < IR_EQ || cmp->op > IR_GE ||
            (br->op != IR_BRANCH_EQ && br->op != IR_BRANCH_NE) ||
            br->result.value != code[i + 1].result.value ||
            br->arg1.kind != IR_TEMP || br->arg1.value != cmp->result.value ||
            br->arg2.kind != IR_IMMEDIATE || br->arg2.value ||
            w->temps[cmp->result.value / 4].last != j) continue;
        // 把复制的条件和展开的循环体计入短分支上限，防止长函数跳转超出范围。
        // 先为尾部判断预留空间。连判断都放不下时，不建立这个循环的优化计划。
        if (j - head > budget) continue;
        budget -= j - head;
        plan[i].head = head;
        plan[i].compare = j - 1;
        // 计算展开因子后只统计额外的副本。空间不足时仍可保留尾部判断，只把展开倍数降为一。
        int factor = unrollFactor(w, code, i, plan[i]);
        int extra = (factor - 1) * (i - j - 1);
        plan[i].factor = extra <= budget ? factor : 1;
        if (extra <= budget) budget -= extra;
        // 在循环体入口和回跳处分别登记计划。writeMips 扫描到这两个位置时执行不同的处理。
        plan[j + 1].tail = i;
        plan[j + 1].bodyLabel = code[head].result.value + 1;
    }
}

/* 只有迭代次数已知、步长为一、无其他入口和出口的短循环才能成组展开。
 * i 必须是局部 int，且循环体中只有末尾的 i=i+1 会改变它。
 * 因子整除次数才能省掉余数循环，否则维持一次一轮。 */
static int unrollFactor(const MipsWriter *w, const IrQuad *code, int tail, LoopPlan plan)
{
    // tail 指向回跳，比较之后还有一条退出分支，因此正文从 compare+2 开始。返回 1 表示不展开。
    int head = plan.head, body = plan.compare + 2;
    if (plan.compare != head + 2 || tail - body < 3 || tail - body > 24) return 1;
    const IrQuad *init = &code[head - 1], *read = &code[head + 1], *cmp = &code[head + 2];
    // 匹配初值写入、读取同一变量、与常量上界比较以及条件失败退出，只有这样才能静态计算次数。
    if (init->op != IR_STORE || init->result.kind != IR_OBJECT ||
        init->arg1.kind != IR_IMMEDIATE || init->arg2.value != 4 ||
        read->op != IR_LOAD || read->arg1.kind != IR_OBJECT ||
        read->arg1.value != init->result.value || cmp->op != IR_LT ||
        cmp->arg1.kind != IR_TEMP || cmp->arg1.value != read->result.value ||
        cmp->arg2.kind != IR_IMMEDIATE || code[head + 3].op != IR_BRANCH_EQ) return 1;
    int id = init->result.value;
    const IrObject *obj = &w->program->objects[id];
    // 只接受局部四字节标量，避免数组别名、全局改写或字符截断影响计数器。
    if (obj->isGlobal || obj->isArray || obj->isArrayParameter || obj->width != 4) return 1;
    const IrQuad *load = &code[tail - 3], *step = load + 1, *store = load + 2;
    // 从末尾反查 LOAD i、ADD 1、STORE i 的结果传递关系，避免把另一个变量的自增当作步长。
    if (load->op != IR_LOAD || load->arg1.kind != IR_OBJECT || load->arg1.value != id ||
        step->op != IR_ADD || step->arg1.kind != IR_TEMP ||
        step->arg1.value != load->result.value || step->arg2.kind != IR_IMMEDIATE ||
        step->arg2.value != 1 || store->op != IR_STORE || store->result.kind != IR_OBJECT ||
        store->result.value != id || store->arg1.kind != IR_TEMP ||
        store->arg1.value != step->result.value) return 1;
    // 正文允许其他赋值和普通计算。额外修改 i、调用或中途跳转都会破坏固定迭代次数的假设。
    for (int j = body; j < tail - 3; j++)
    {
        if (code[j].op == IR_STORE)
        {
            if (code[j].result.kind == IR_OBJECT && code[j].result.value == id) return 1;
        }
        else if (!calculation(code[j].op)) return 1;
    }
    // 检查函数中还有没有其他边跳回循环头，例如 continue，这些路径可能绕过整组展开。
    for (int j = 1; code[j].op != IR_FUNC_END; j++)
        if (j != head && j != tail && code[j].result.kind == IR_LABEL &&
            code[j].result.value == code[head].result.value) return 1;
    // 用宽整数求次数，零次或负次数保持原逻辑。优先选择整除次数且展开后不超过 64 条的较大因子。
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
    // position 用来核对最后一次使用。只合并四字节写入，并排除需要额外掩码的字符截断。
    if (!w->temps || q->result.kind != IR_TEMP || q->op < IR_ADD || q->op > IR_GE ||
        q->op == IR_TRUNC_CHAR || q[1].op != IR_STORE || q[1].arg2.value != 4 ||
        q[1].result.kind != IR_OBJECT || q[1].arg1.kind != IR_TEMP ||
        q[1].arg1.value != q->result.value ||
        w->temps[q->result.value / 4].last != position + 1) return 0;
    // 例如 ADD x,1,t20 后紧跟 STORE t20,4,v3，若 v3 绑定 $s1，直接把加法结果写到 $s1。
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
    // LOAD 的地址在 arg1，STORE 的地址在 result。必须确认下一条用的是本次计算出的地址。
    const IrQuad *use = q + 1;
    if (use->op != IR_LOAD && use->op != IR_STORE) return 0;
    IrOperand addr = use->op == IR_LOAD ? use->arg1 : use->result;
    if (addr.kind != IR_TEMP || addr.value != q->result.value) return 0;
    const char *base;
    long long offset;
    // 直接取局部对象地址时可以用 $fp 加对象偏移。全局标签和超范围偏移继续走普通寻址。
    if (q->op == IR_ADDR)
    {
        const IrObject *obj = &w->program->objects[q->arg1.value];
        if (obj->isGlobal || !fits16(obj->offset)) return 0;
        base = "$fp";
        offset = obj->offset;
    }
    else
    {
        // 常量下标按元素宽度换算字节数。动态下标不能直接编码进访存指令的立即数字段。
        if (q->arg2.kind != IR_IMMEDIATE) return 0;
        offset = (q->op == IR_INDEX_WORD ? 4LL : 1LL) * q->arg2.value;
        if (!fits16(offset)) return 0;
        base = sourceReg(w, q->arg1, "$t2");
    }
    // 读取时优先直接写入目标寄存器，没分配时才经 $t0 用栈槽保存。
    if (use->op == IR_LOAD)
    {
        const char *dst = binding(w, use->result);
        stackAccess(w->out, use->arg2.value == 1 ? "lbu" : "lw", dst ? dst : "$t0",
                    base, (int)offset);
        if (!dst) saveTemporary(w->out, "$t0", use->result);
    }
    else
    {
        // 写入时地址和数据分开准备，按实际存储宽度选 sb 或 sw。
        const char *src = sourceReg(w, use->arg1, "$t0");
        stackAccess(w->out, use->arg2.value == 1 ? "sb" : "sw", src, base, (int)offset);
    }
    return 1;
}

/* 向前查找同一段直线代码中的临时量定义。这里只匹配短循环，遇到
 * 无法还原的操作数就退出匹配，不根据临时编号猜测它对应的变量。 */
static const IrQuad *definition(const IrQuad *start, const IrQuad *use, IrOperand value)
{
    // 在 [start,use) 区间从后向前找最近定义。立即数和对象不必查找，找不到时让调用者放弃匹配。
    if (value.kind != IR_TEMP) return NULL;
    while (use > start)
    {
        use--;
        // STORE 的 result 读取目标地址，不会定义这个地址临时量，回溯时要越过它。
        if (use->op != IR_STORE && use->result.kind == IR_TEMP &&
            use->result.value == value.value) return use;
    }
    return NULL;
}

// 只接受已经驻留寄存器的 32 位局部标量，数组地址和字符截断另行处理。
// 判断 x 能否作为简化循环中的计数器、界限或累加器。只接受有寄存器绑定的局部 int 标量。
static const char *scalarReg(const MipsWriter *w, IrOperand x)
{
    if (x.kind != IR_OBJECT) return NULL;
    const IrObject *o = &w->program->objects[x.value];
    if (o->isGlobal || o->isArray || o->isArrayParameter || o->width != 4) return NULL;
    return binding(w, x);
}

// 把回溯得到的 LOAD 还原为原始对象寄存器。返回 NULL 表示不能证明来源符合要求。
static const char *readScalar(const MipsWriter *w, const IrQuad *q)
{
    return q && q->op == IR_LOAD && q->arg2.value == 4 ? scalarReg(w, q->arg1) : NULL;
}

/* 计算 T(x) = x*(x-1)/2 的低 32 位。先把偶数因子除二，避免先乘再除
 * 丢掉第 33 位。x 为负奇数时算术右移正好得到 (x-1)/2。
 * 等价形式为 (x >> 1) * (x - 1 + (x & 1))，乘积只取 LO。 */
static void triangular(FILE *out, const char *x)
{
    // 结果放在 $t0，$t1 临时保存右移后的因子。例如 x=5 时得到 2×5，x=6 时得到 3×5。
    fprintf(out, "    sra $t1, %s, 1\n    andi $t0, %s, 1\n    addiu $t0, $t0, -1\n"
                 "    addu $t0, $t0, %s\n    mult $t0, $t1\n    mflo $t0\n", x, x, x);
}

/* a[i] = value; i = i + 1; 可把首地址和起始偏移放到循环外。
 * value 限定为立即数或寄存器里的标量（包括 i 本身），只允许一次数组写入。
 * 上层已经证明循环条件为 i < limit，递增到相等时结束不会发生有符号回绕。 */
static int reduceFill(const MipsWriter *w, const IrQuad *body, const IrQuad *end,
                      const char *index, const char *limit, int constant, int label)
{
    // body 指向循环体，end 指向回跳。index 和 limit 是计数器和上界寄存器，label 用于生成唯一汇编标签。
    const IrQuad *store = NULL;
    // 跳过末尾的自增加法和写回，只接受一次数组写入及其寻址准备。第二次 STORE 或其他计算都使匹配失败。
    for (const IrQuad *q = body; q < end - 2; q++)
    {
        if (q->op == IR_STORE && !store) store = q;
        else if (q->op != IR_ADDR && q->op != IR_INDEX_WORD && q->op != IR_INDEX_BYTE &&
                 !(q->op == IR_LOAD && q->arg1.kind == IR_OBJECT)) return 0;
    }
    // 数组元素的目的地址必须是临时量。沿定义回溯，确认下标恰好是计数器 i。
    if (!store || store->result.kind != IR_TEMP) return 0;
    const IrQuad *address = definition(body, store, store->result);
    if (!address || (address->op != IR_INDEX_WORD && address->op != IR_INDEX_BYTE) ||
        readScalar(w, definition(body, address, address->arg2)) != index) return 0;
    // 只接受实体数组的首地址，或从数组形参槽加载的指针，不能从未知地址猜测数组来源。
    const IrQuad *base = definition(body, address, address->arg1);
    if (!base || base->arg1.kind != IR_OBJECT ||
        (base->op != IR_ADDR && !(base->op == IR_LOAD &&
          w->program->objects[base->arg1.value].isArrayParameter))) return 0;
    // 写入值可为常量或寄存器中可追踪的局部值。若直接写 i，循环内保留 i 的逐次递增。
    const char *value = readScalar(w, definition(body, store, store->arg1));
    if (!value && store->arg1.kind != IR_IMMEDIATE) return 0;
    FILE *out = w->out;
    int stride = address->op == IR_INDEX_WORD ? 4 : 1;
    // 实体数组用取地址操作。数组形参本身存放指针，按绑定情况从寄存器或内存取得。
    if (base->op == IR_ADDR) loadAddress(w, "$t0", base->arg1);
    else if (binding(w, base->arg1)) copyReg(out, "$t0", binding(w, base->arg1));
    else objectAccess(w, "lw", "$t0", base->arg1);
    // constant 表示上界来自立即数。正文前两条是比较，可从那里取得实际的界限值。
    if (constant) loadInto(w, limit, body[-2].arg2);
    if (!value) value = sourceReg(w, store->arg1, "$t1");
    // 循环外计算首个元素的地址。int 的起始下标乘四，char 的起始下标直接加到基址。
    if (stride == 4)
        fprintf(out, "    sll $t2, %s, 2\n    addu $t0, $t0, $t2\n", index);
    else fprintf(out, "    addu $t0, $t0, %s\n", index);
    // 每轮存一次、指针前进一个元素、计数器加一。用不等回跳省掉重新计算 a[i] 的开销。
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
    // loop 给出条件和入口下标，tail 指向原回跳。成功返回 1，告诉外层整段正文和回边已经输出。
    const IrQuad *head = code + loop.head, *cmp = code + loop.compare;
    const IrQuad *body = cmp + 2, *end = code + tail;
    // 先检查短循环的外形。end[-1] 是最后一次存储，其来源必须是紧邻的加一运算。
    if (cmp->op != IR_LT || cmp[1].op != IR_BRANCH_EQ || end - body < 5 ||
        end - body > 14 || end[-2].op != IR_ADD || end[-1].op != IR_STORE ||
        end[-2].arg2.kind != IR_IMMEDIATE || end[-2].arg2.value != 1 ||
        end[-1].arg2.value != 4 || definition(body, end - 1, end[-1].arg1) != end - 2)
        return 0;
    // 条件中的 i、自增加法的输入和最终写回必须对应同一局部寄存器，不能仅凭操作码相似就替换。
    const char *index = scalarReg(w, end[-1].result);
    if (!index || readScalar(w, definition(body, end - 2, end[-2].arg1)) != index ||
        readScalar(w, definition(head, cmp, cmp->arg1)) != index) return 0;
    // 上界为立即数时预留 $t8，否则必须能追踪到独立标量。条件里的其他计算若不能证明安全就拒绝替换。
    int constant = cmp->arg2.kind == IR_IMMEDIATE;
    const char *limit = constant ? "$t8" : readScalar(w, definition(head, cmp, cmp->arg2));
    if (!limit || limit == index) return 0;
    for (const IrQuad *j = head + 1; j < cmp; j++)
        if (!readScalar(w, j)) return 0;

    // 填充和求和共用上面的计数器检查。先试数组填充，成功后不再尝试求和。
    if (reduceFill(w, body, end, index, limit, constant, head->result.value)) return 1;
    const IrQuad *add = NULL;
    int indirect = 0;
    for (const IrQuad *j = body; j < end - 2; j++)
    {
        // indirect 统计通过临时地址读取的次数，用来区分逐项读数组和每轮加一个标量。
        if (j->op == IR_LOAD)
        {
            if (j->arg1.kind == IR_TEMP) indirect++;
            continue;
        }
        if (j->op == IR_ADDR || j->op == IR_INDEX_WORD || j->op == IR_INDEX_BYTE) continue;
        // 除寻址与读取外，只接受一组 ADD 后接 STORE 的累加操作，且写回值必须来自这条 ADD。
        if (j->op != IR_ADD || add || j[1].op != IR_STORE || j[1].arg2.value != 4 ||
            definition(body, j + 1, j[1].arg1) != j) return 0;
        add = j++;
    }
    if (!add) return 0;
    // 累加器不能同时充当计数器或上界，否则加法会改变循环次数。
    const char *sum = scalarReg(w, add[1].result);
    if (!sum || sum == index || sum == limit) return 0;
    IrOperand term = add->arg2;
    // 允许 sum+x 和 x+sum 两种顺序。找到代表旧 sum 的那一侧后，另一侧就是增量 term。
    if (readScalar(w, definition(body, add, add->arg1)) != sum)
    {
        if (readScalar(w, definition(body, add, add->arg2)) != sum) return 0;
        term = add->arg1;
    }
    const IrQuad *value = definition(body, add, term);
    const char *factor = readScalar(w, value);
    if (factor == sum) return 0; // sum += sum 是倍增，不是固定增量
    FILE *out = w->out;
    // 数组元素可能各不相同，保留每次读取，只把重复寻址改成指针递增。
    if (indirect)
    {
        // 数组累加保留每一次读取，只把首址和下标乘法移出循环。
        // 只接受一次间接读取，且必须能从累加项回溯到 a[i]，不能跳过额外的数组访问。
        if (indirect != 1 || !value || value->op != IR_LOAD) return 0;
        const IrQuad *address = definition(body, value, value->arg1);
        if (!address || (address->op != IR_INDEX_WORD && address->op != IR_INDEX_BYTE) ||
            readScalar(w, definition(body, address, address->arg2)) != index) return 0;
        const IrQuad *base = definition(body, address, address->arg1);
        if (!base || base->arg1.kind != IR_OBJECT ||
            (base->op != IR_ADDR && !(base->op == IR_LOAD &&
              w->program->objects[base->arg1.value].isArrayParameter))) return 0;
        // stride 表示相邻元素相隔的字节数。实体数组取地址，数组形参取已有指针。
        int stride = address->op == IR_INDEX_WORD ? 4 : 1;
        if (base->op == IR_ADDR) loadAddress(w, "$t0", base->arg1);
        else if (binding(w, base->arg1)) copyReg(out, "$t0", binding(w, base->arg1));
        else objectAccess(w, "lw", "$t0", base->arg1);
        if (constant) loadInto(w, limit, cmp->arg2);
        // $t0 指向当前元素，$t1 指向尾后位置，循环只更新当前指针。
        // $t0 从 a[i] 开始，$t1 指向不再读取的 a[limit]。按元素宽度缩放两个下标。
        if (stride == 4)
            fprintf(out, "    sll $t1, %s, 2\n    addu $t1, $t0, $t1\n"
                         "    sll $t2, %s, 2\n    addu $t0, $t0, $t2\n", limit, index);
        else
            fprintf(out, "    addu $t1, $t0, %s\n    addu $t0, $t0, %s\n", limit, index);
        // 每轮读取并累加一个元素，移动指针后比较终点。退出后再统一恢复计数器的最终值。
        fprintf(out, "sum_scan_%d:\n    %s $t2, 0($t0)\n    addu %s, %s, $t2\n"
                     "    addiu $t0, $t0, %d\n    bne $t0, $t1, sum_scan_%d\n    nop\n",
                head->result.value, value->arg2.value == 4 ? "lw" : "lbu",
                sum, sum, stride, head->result.value);
    }
    else
    {
        // 标量分支只接受寄存器中的局部值或立即数，来源无法证明时交回通用循环生成。
        if (!factor && term.kind != IR_IMMEDIATE) return 0;
        if (constant) loadInto(w, limit, cmp->arg2);
        // 加的是 i 本身时，用 T(limit) 减去 T(i)。例如从 2 加到 4，结果是 T(5)-T(2)=9。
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
            // 固定增量的总贡献为 (limit-i) 乘以增量。增量恰好为 1 时连乘法也可以省掉。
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
    // 正文已经由主扫描输出一次。展开四倍时这里只需再生成三份，每份仍按原顺序执行。
    int factor = plan.factor;
    for (int copy = 1; copy < factor; copy++)
        for (int j = plan.compare + 2; j < tail; j++)
        {
            // 匹配相邻两条时额外跳过一条，防止同一次写入被输出两次。
            if (combineStore(w, code + j, j) || foldAddress(w, code + j, j)) j++;
            else fastInstruction(w, code + j);
        }
    // 完成整组后重新计算条件前缀，再反向分支回正文。保留循环头供首次判断和原有跳转使用。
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

    // entry 是函数头在整个程序中的下标。循环计划表申请失败只会停用循环改写，仍可使用单条指令优化。
    size_t entry = 0;
    LoopPlan *plans = program->optimized ? calloc(program->size, sizeof(*plans)) : NULL;
    MipsWriter writer = {.out = output, .program = program};
    for (size_t i = 0; i < program->size; i++)
    {
        if (program->data[i].op == IR_FUNC_BEGIN) entry = i;
        // i 用于全程序寻址，pos 是相对函数头的位置，必须和分配寄存器时记录的 last 使用同一坐标。
        int pos = (int)(i - entry);
        // 走到循环体时，入口判断已生成。先试整体替换，成功则跳过已处理的原正文和回跳。
        if (plans && plans[i].bodyLabel)
        {
            int tail = plans[i].tail;
            if (reduceSum(&writer, program->data + entry, tail, plans[entry + tail]))
            {
                i = entry + tail;
                continue;
            }
            // 整体替换失败时保留原正文，在它之前写标签，供尾部条件成立时直接跳回。
            fprintf(output, "loop_body_%d:\n", plans[i].bodyLabel - 1);
        }
        // 原始无条件回跳的位置改为额外的展开副本和尾部判断，避免再次输出旧 JUMP。
        if (plans && plans[i].head)
        {
            loopTail(&writer, program->data + entry, pos, plans[i]);
            continue;
        }
        // 两条相邻 IR 可以合并时，一次生成两条的效果，额外推进 i。没有生存区间信息就不会触发合并。
        if (combineStore(&writer, &program->data[i], pos) ||
            foldAddress(&writer, &program->data[i], pos))
        {
            i++;
            continue;
        }
        // 比较结果只供下一条分支使用时，直接输出合并分支。参数 0 表示仍按原方向跳转。
        if (compareBranch(&writer, &program->data[i], pos, 0))
        {
            i++; // 下一条条件跳转已经一起输出
            continue;
        }
        // 所有局部匹配均失败时按单条指令翻译。异常退出要释放尚未来得及在函数尾释放的表。
        if (!writeInstruction(&writer, &program->data[i], (int)i))
        {
            free(plans);
            free(writer.objects);
            free(writer.temps);
            // 任一四元式翻译失败立即向调用者报告失败，停止生成后续汇编。
            return 0;
        }
        // 必须先翻译 FUNC_BEGIN 完成寄存器分配，再用本函数的生存区间规划循环。
        if (plans && i == entry) planLoops(&writer, program->data + i, plans + i);
    }
    free(plans);
    return ferror(output) == 0;
}
