// 阅读顺序：从文件末尾 optimizeIr 开始，沿 optimizeFunctions 看每轮的三步，再看 inlineLeaves。
// 这里的 code 指向编译器内存中的四元式。t12 表示目标函数帧内偏移 12，分析表用 12 / 4 作下标。
#include "ir.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* 只跟踪不会被数组指针间接修改的槽。数组形参本身是固定的指针槽，
 * 被指向的元素仍按间接访存处理。全局变量和 static 可能被别的函数改写。 */
static int localSlot(const IrProgram *p, IrOperand x)
{
    // 先检查操作数种类才可查对象表。只有非全局、非数组的对象才能按独立槽分析。
    return x.kind == IR_OBJECT && !p->objects[x.value].isGlobal &&
           !p->objects[x.value].isArray;
}

// 两个操作数必须同时满足种类和编号相等。立即数 8、对象 v8 和临时量 t8 不能混用。
static int same(IrOperand a, IrOperand b)
{
    return a.kind == b.kind && a.value == b.value;
}

// 只识别有两条后继路径的相等、不等分支。无条件跳转 IR_JUMP 由调用者单独处理。
static int branch(IrOpcode op)
{
    return op == IR_BRANCH_EQ || op == IR_BRANCH_NE;
}

// 在本 IR 的语义下，返回真表示结果无人使用时可删掉该指令。函数调用、输入输出及写内存都不能这样删。
static int pure(IrOpcode op)
{
    return op == IR_MOVE || op == IR_ADDR || op == IR_INDEX_BYTE ||
           op == IR_INDEX_WORD || op == IR_LOAD || (op >= IR_ADD && op <= IR_GE);
}

// 保留原来的结果编号，便于下一次传播及删除未使用的 MOVE。
static void replaceValue(IrQuad *q, IrOperand value)
{
    // 例如 ADD 2,3,t8 改成 MOVE 5,-,t8。保留 result，后面使用 t8 的指令无需立即重写。
    q->op = IR_MOVE;
    q->arg1 = value;
    q->arg2 = (IrOperand){0};
}

/* 先尝试常量折叠，再去掉恒等运算。避开依赖除数非零的 0/x 等变换。 */
static void simplify(IrQuad *q)
{
    // a、b 是当前操作数的副本。evaluateIrOperation 成功时通过 n 带回计算结果。
    IrOperand a = q->arg1, b = q->arg2;
    int n;
    // TRUNC_CHAR 只需要一个输入。无法安全求值时继续保留运算，例如除数为零。
    if (a.kind == IR_IMMEDIATE && (b.kind == IR_IMMEDIATE || q->op == IR_TRUNC_CHAR)
        && evaluateIrOperation(q->op, a.value, b.value, &n))
    {
        replaceValue(q, (IrOperand){IR_IMMEDIATE, n});
        return;
    }
    // 可交换运算把立即数放到右侧，方便选择 addiu 等指令和识别重复表达式。
    if ((q->op == IR_ADD || q->op == IR_MUL || q->op == IR_EQ || q->op == IR_NE)
        && (a.kind < b.kind || (a.kind == b.kind && a.value > b.value)))
    {
        q->arg1 = b;
        q->arg2 = a;
        // 交换后同步更新局部副本，下面的恒等式判断依赖新的右操作数 b。
        a = q->arg1;
        b = q->arg2;
    }
    // 右边必须是确切的数值，不能把临时量编号 0 当成常量 0。
    if (b.kind != IR_IMMEDIATE) return;
    // 加减零、下标零、乘除一都保留左值。下标零得到的仍然是地址。
    if ((b.value == 0 && (q->op == IR_ADD || q->op == IR_SUB ||
                          q->op == IR_INDEX_BYTE || q->op == IR_INDEX_WORD)) ||
        (b.value == 1 && (q->op == IR_MUL || q->op == IR_DIV)))
    {
        replaceValue(q, a);
    }
    // 乘零和对一取余的结果都是零。产生左操作数的调用若有副作用，仍由后面的消除阶段保留。
    else if ((q->op == IR_MUL && b.value == 0) || (q->op == IR_MOD && b.value == 1))
    {
        replaceValue(q, (IrOperand){IR_IMMEDIATE, 0});
    }
}

/* 用指令位置记录值在哪个基本块内有效。遇到标签或跳转只需移动块起点。 */
typedef struct
{
    // position 是记录产生时的指令下标，0 表示没有记录。value 是可代替原操作数的值。
    size_t position;
    IrOperand value;
} Known;

// 只替换当前基本块内已知的临时量。例如 start=8 时，第 5 条留下的记录已经过期。
static IrOperand resolve(Known *temps, size_t start, IrOperand x)
{
    if (x.kind == IR_TEMP && temps[x.value / 4].position >= start)
        return temps[x.value / 4].value;
    return x;
}

/* 顺序扫描一个函数。temp 的下标是帧内字偏移，slot 用符号编号索引。
 * 纯计算和基址进入公共表达式表，内存读取单独跟踪写入边界。
 * 哈希冲突时覆盖旧项，命中后还要逐字段比对。 */
static void propagate(const IrProgram *p, IrQuad *code, size_t n, size_t words)
{
    // temps 按临时槽索引，slots 按对象编号索引，expressions 按哈希值保存候选指令下标。
    Known *temps = calloc(words, sizeof(*temps));
    Known *slots = calloc(p->objectCount, sizeof(*slots));
    size_t *expressions = calloc(n, sizeof(*expressions));
    // 辅助表申请不全就跳过传播，此时尚未改写 code。
    if (!temps || !slots || !expressions) goto done;
    // start 限制值传播的基本块范围，memoryStart 额外限制可能通过别名改变的内存值。
    size_t start = 1, memoryStart = 1;
    // 跳过首尾的 FUNC_BEGIN 和 FUNC_END，保证下面查看 code[i+1] 时仍在本函数内。
    for (size_t i = 1; i + 1 < n; i++)
    {
        IrQuad *q = &code[i];
        if (q->op == IR_MARK) start = i;
        // 全局对象、数组和指针形参会产生别名。遇到可能写内存的调用或输入，
        // 清除所有可别名的读写记录；局部标量及已经算好的地址仍然有效。
        if (q->op == IR_CALL || q->op == IR_READ_STRING) memoryStart = i;
        // 先把输入换成已知值，再处理当前指令。例如 ADD t8,2 在 t8 已知为 3 时可继续折叠。
        q->arg1 = resolve(temps, start, q->arg1);
        q->arg2 = resolve(temps, start, q->arg2);
        if (q->op == IR_STORE)
        {
            // STORE.result 是被读取的地址，不能当作新定义的临时量。
            q->result = resolve(temps, start, q->result);
            // 间接写入可能通过另一根指针修改同一元素，因此停止复用更早的内存读取。
            if (!localSlot(p, q->result)) memoryStart = i;
            // 直接写 vN 时可以记下写入的值，后续 LOAD vN 有机会直接使用它。
            if (q->result.kind == IR_OBJECT)
            {
                Known *slot = &slots[q->result.value];
                *slot = (Known){i, q->arg1};
                // 字节存储只保留低八位。例如 300 写入 char 再读取为 44，不能直接传播 300。
                if (q->arg2.value == 1)
                {
                    if (q->arg1.kind == IR_IMMEDIATE) slot->value.value &= 255;
                    else slot->position = 0; // 未知的高位必须经过真正的字节截断
                }
            }
        }
        // 只有定义临时量的指令进入此分支。STORE 已在上面单独处理。
        else if (q->result.kind == IR_TEMP)
        {
            if (q->op == IR_LOAD && q->arg1.kind == IR_OBJECT)
            {
                const IrObject *obj = &p->objects[q->arg1.value];
                // 常量标量的初值可以直接替代读取。数组有多个元素，不能一律取 initial[0]。
                if (obj->isConst && !obj->isArray && obj->initialCount)
                    replaceValue(q, (IrOperand){IR_IMMEDIATE, obj->initial[0]});
            }
            if (q->op == IR_LOAD && q->arg1.kind == IR_TEMP)
            {
                // 只在最近 16 条内查找完全相同的地址。任何间接写入都截断搜索，
                // 因此即使两个不同的形参指向同一数组，也不会读到旧值。
                size_t lower = memoryStart > start ? memoryStart : start;
                if (i > 16 && lower < i - 16) lower = i - 16;
                for (size_t j = i; j > lower; )
                {
                    const IrQuad *prev = &code[--j];
                    // 同一地址按字节读和按字读可能得到不同的值，必须先核对宽度。
                    if (!same(prev->arg2, q->arg2)) continue;
                    // 前面从相同地址读过且没有可能改写它的操作，直接复用那次读取的结果。
                    if (prev->op == IR_LOAD && same(prev->arg1, q->arg1))
                    {
                        replaceValue(q, prev->result);
                        break;
                    }
                    // 找到对应写入时，字存储可直接转发原值，字节存储需要显式截断。
                    if (prev->op == IR_STORE && same(prev->result, q->arg1))
                    {
                        if (q->arg2.value == 4) replaceValue(q, prev->arg1);
                        else
                        {
                            q->op = IR_TRUNC_CHAR;
                            q->arg1 = prev->arg1;
                            q->arg2 = (IrOperand){0};
                        }
                        break;
                    }
                }
            }
            if (q->op == IR_LOAD && q->arg1.kind == IR_OBJECT)
            {
                Known *slot = &slots[q->arg1.value];
                // 局部独立槽只检查基本块边界。全局对象还要确认记录晚于最近可能修改内存的操作。
                if (slot->position >= start &&
                    (localSlot(p, q->arg1) || slot->position >= memoryStart))
                    replaceValue(q, slot->value);
                // 没有有效记录时保留本次 LOAD，把本次结果登记为后续读取的候选值。
                else *slot = (Known){i, q->result};
            }
            simplify(q);
            // char 运算可能紧跟 TRUNC_CHAR t,t。截断后 t 不再代表原表达式。
            int overwritten = code[i + 1].op == IR_TRUNC_CHAR &&
                              same(code[i + 1].result, q->result);
            // LOAD 的有效性取决于内存，MOVE 已经是复制，两者都不放进纯表达式表。
            if (!overwritten && pure(q->op) && q->op != IR_LOAD && q->op != IR_MOVE)
            {
                size_t key = ((size_t)q->op * 65537u + (unsigned)q->arg1.value * 1009u
                              + (unsigned)q->arg2.value) % n;
                size_t prev = expressions[key];
                const IrQuad *old = &code[prev];
                // 哈希相同只说明值得比较。操作码和两个操作数完全相同，且旧结果在当前块内时才能复用。
                if (prev >= start && old->op == q->op && same(old->arg1, q->arg1)
                    && same(old->arg2, q->arg2))
                    replaceValue(q, old->result);
                else
                    expressions[key] = i;
            }
            // MOVE 可以直接传播其来源。其他指令暂时只能用它们自己的结果编号代表计算值。
            temps[q->result.value / 4] = (Known){i, q->op == IR_MOVE ? q->arg1 : q->result};
        }
        // 跳转和返回结束当前块。即使下一条没有标签，也不能沿用本块的传播记录。
        if (branch(q->op) || q->op == IR_JUMP || q->op == IR_RETURN) start = i + 1;
    }
done:
    free(temps);
    free(slots);
    free(expressions);
}

// 根据保留标志原地压紧当前函数，FUNC_BEGIN 和 FUNC_END 必须成对保留。
static size_t compact(IrQuad *code, size_t n, const unsigned char *keep)
{
    // out 是下一个写入下标，始终不超过读取下标 i。保持原顺序并返回有效指令条数。
    size_t out = 0;
    for (size_t i = 0; i < n; i++)
        if (keep[i]) code[out++] = code[i];
    return out;
}

/* 折叠已知分支，将 “条件跳到下一块 + 无条件跳到另一块” 改成反向分支。
 * 然后沿顺序边、跳转边做可达性遍历，保留真正能执行的指令。 */
static size_t controlFlow(IrQuad *code, size_t n, size_t *labels, unsigned char *keep)
{
    // work 是待访问指令下标栈。申请失败时直接返回原长度，避免只完成一半的控制流改写。
    size_t *work = calloc(n, sizeof(*work));
    if (!work) return n;
    // 第一次扫描先简化分支。下标 0 的函数头留在原处，后面的指令从 1 开始写。
    size_t out = 1;
    for (size_t i = 1; i + 1 < n; i++)
    {
        IrQuad q = code[i];
        if (branch(q.op))
        {
            // 两个立即数可以直接比较。两个完全相同的操作数也能确定相等，即使不知道具体数值。
            if ((q.arg1.kind == IR_IMMEDIATE && q.arg2.kind == IR_IMMEDIATE) ||
                same(q.arg1, q.arg2))
            {
                // 相等分支要求 same 为真，不等分支要求它为假。条件恒假就略过这条分支，恒真就改成直接跳转。
                if ((q.op == IR_BRANCH_EQ) != same(q.arg1, q.arg2)) continue;
                q = (IrQuad){.op = IR_JUMP, .result = q.result};
            }
            // 例如 BEQ a,b,L1 后接 JUMP L2 和 L1 标签，可改成 BNE a,b,L2，相等时顺序进入 L1。
            else if (code[i + 1].op == IR_JUMP && i + 2 < n &&
                     code[i + 2].op == IR_MARK && same(code[i + 2].result, q.result))
            {
                q.op = q.op == IR_BRANCH_EQ ? IR_BRANCH_NE : IR_BRANCH_EQ;
                // ++i 一并消费紧随其后的 JUMP，避免下一轮再把它写出。
                q.result = code[++i].result;
            }
        }
        // 目标紧挨当前指令时，跳转和顺序执行到达同一位置，可以删掉跳转。
        if ((q.op == IR_JUMP || branch(q.op)) && code[i + 1].op == IR_MARK &&
            same(q.result, code[i + 1].result)) continue;
        // 必须记录整理后的下标 out，原下标 i 可能已因删除前面的指令失效。
        if (q.op == IR_MARK) labels[q.result.value] = out;
        code[out++] = q;
    }
    code[out++] = code[n - 1];
    n = out;
    // 第二次扫描从函数入口找可达指令。keep 为 0 表示未访问，1 表示保留，2 表示仍有跳转引用该标签。
    memset(keep, 0, n);
    size_t top = 0;
    work[top++] = 0;
    // 函数尾必须保留。提前标记它还能阻止遍历继续越过末尾。
    keep[0] = keep[n - 1] = 1;
    while (top)
    {
        size_t i = work[--top];
        IrQuad q = code[i];
        // 处理跳往标签的边。入栈时就标记，循环回边不会让同一位置反复入栈。
        if (q.op == IR_JUMP || branch(q.op))
        {
            size_t next = labels[q.result.value];
            if (!keep[next]) work[top++] = next;
            keep[next] = 2; // 还有跳转引用此标签
        }
        // 条件跳转还有条件不成立时的顺序路径。无条件跳转和返回则没有这条路径。
        if (q.op != IR_JUMP && q.op != IR_RETURN && !keep[i + 1])
        {
            keep[i + 1] = 1;
            work[top++] = i + 1;
        }
    }
    // 仅靠顺序执行到达的标签可以删除，标签后面可达的指令仍保留。
    for (size_t i = 1; i + 1 < n; i++)
        if (code[i].op == IR_MARK && keep[i] != 2) keep[i] = 0;
    free(work);
    return compact(code, n, keep);
}

// 活跃集合只包含本函数中直接读写的局部槽。每个标签存一行位图。
// 用位图表示活跃集合。例如编号 70 落在 bits[1] 的第 6 位，返回该位是否为 1。
static int live(const uint64_t *bits, size_t id)
{
    return (bits[id / 64] >> (id % 64)) & 1;
}

// present 为真就置位，表示后面还会读这个值。否则清位，其他变量的位保持不变。
static void update(uint64_t *bits, size_t id, int present)
{
    uint64_t mask = UINT64_C(1) << (id % 64);
    if (present) bits[id / 64] |= mask;
    else bits[id / 64] &= ~mask;
}

/* 逆向活跃变量分析。跳转取目标入口集合，条件跳转合并两条后继边。
 * 反复扫描直到所有标签的入口集合稳定，确保循环回边也参与计算。
 * 临时量由表达式从左到右产生，不跨迭代传递，按最后一次使用逆推即可。 */
static size_t eliminate(const IrProgram *p, IrQuad *code, size_t n, size_t words,
                        size_t *labels, unsigned char *keep)
{
    // id 将稀疏的对象编号压成从 1 开始的连续编号。needed 单独按临时槽记录计算结果是否有用。
    size_t *id = calloc(p->objectCount, sizeof(*id));
    unsigned char *needed = calloc(words, 1);
    uint64_t *sets = NULL;
    if (!id || !needed) goto done;
    // 第 0 行留给当前集合 now，每个标签再分配一行，存放从这个标签开始可能读到的值。
    size_t rows = 1, count = 0;
    for (size_t i = 1; i + 1 < n; i++)
    {
        IrQuad q = code[i];
        if (q.op == IR_MARK) labels[q.result.value] = rows++;
        // LOAD 的对象在 arg1，STORE、PARAM 的目的对象在 result。只给独立局部槽编号。
        IrOperand x = q.op == IR_LOAD ? q.arg1 : q.result;
        if (localSlot(p, x) && !id[x.value]) id[x.value] = ++count;
    }
    // 每行由 stride 个 64 位整数构成。编号 0 保留，所以 count 恰好是 64 时也需要第二个整数。
    size_t stride = count / 64 + 1;
    if (rows > 4000000 / stride) goto done; // 极大函数保守保留原指令
    sets = calloc(rows * stride, sizeof(*sets));
    if (!sets) goto done;
    uint64_t *now = sets;
    size_t bytes = stride * sizeof(*sets);
    int changed;
    do
    {
        // 每轮从函数出口的空集合逆推。标签行保留上一轮信息，供回边查询。
        memset(now, 0, bytes);
        changed = 0;
        for (size_t i = n - 2; i > 0; i--)
        {
            IrQuad q = code[i];
            // RETURN 后面的代码不会顺序执行，清空当前路径继承来的局部变量需求。
            if (q.op == IR_RETURN) memset(now, 0, bytes);
            if (q.op == IR_MARK || q.op == IR_JUMP || branch(q.op))
            {
                // labels 此时存行号，乘 stride 后定位到相应标签的位图首地址。
                uint64_t *target = sets + labels[q.result.value] * stride;
                // 到达标签就更新其入口集合。有变化说明跳往这里的指令可能还需重新分析。
                if (q.op == IR_MARK)
                {
                    if (memcmp(target, now, bytes)) changed = 1;
                    memcpy(target, now, bytes);
                }
                // 无条件跳转只继承目标集合。条件跳转将目标和顺序路径取并集，任一路径要读都算活跃。
                else if (q.op == IR_JUMP) memcpy(now, target, bytes);
                else for (size_t j = 0; j < stride; j++) now[j] |= target[j];
            }
            // 逆向遇到读取时，进入这条指令之前必须已有该对象的值。
            if (q.op == IR_LOAD && localSlot(p, q.arg1))
                update(now, id[q.arg1.value], 1);
            // 先看写出的新值是否有人需要，再清掉该位。更早的旧值已经被这次定义覆盖。
            if ((q.op == IR_STORE || q.op == IR_PARAM) && localSlot(p, q.result))
            {
                // 值在下次被覆盖或函数退出前无人读取，就可以删除此次写入。
                keep[i] = (unsigned char)live(now, id[q.result.value]);
                update(now, id[q.result.value], 0);
            }
            // 全局和间接写入可能被别处观察，不能按局部变量的活跃集合删除。
            else keep[i] = 1;
        }
    } while (changed);

    // 标签入口集合稳定后再处理临时量。首尾标记始终保留，便于下一轮识别函数边界。
    keep[0] = keep[n - 1] = 1;
    for (size_t i = n - 2; i > 0; i--)
    {
        IrQuad q = code[i];
        // 已经删除的写入无需再为其输入保留整条计算链。
        if (!keep[i]) continue;
        if (q.result.kind == IR_TEMP)
        {
            size_t dest = q.result.value / 4;
            // STORE 的 result 是地址输入，必须保留算出这个地址的指令。
            if (q.op == IR_STORE) needed[dest] = 1;
            else
            {
                // CALL 和读入即使结果无用也必须执行。只抛弃无人使用的结果。
                if (!needed[dest])
                {
                    if (pure(q.op))
                    {
                        keep[i] = 0;
                        continue;
                    }
                    // 对有副作用的调用或读入只去掉接收结果的目标，仍保留执行动作。
                    code[i].result = (IrOperand){0};
                }
                // 先杀死定义，再标记输入，处理 TRUNC_CHAR t, -, t。
                needed[dest] = 0;
            }
        }
        // 只有保留的计算才需要追踪它的两个输入。最后按 keep 压紧并返回新长度。
        if (q.arg1.kind == IR_TEMP) needed[q.arg1.value / 4] = 1;
        if (q.arg2.kind == IR_TEMP) needed[q.arg2.value / 4] = 1;
    }
    n = compact(code, n, keep);
done:
    free(needed);
    free(sets);
    free(id);
    return n;
}

/* 每个函数独立优化，不能让同一偏移的 tN 在两个栈帧之间串值。
 * 各轮可能因删掉跳转、合并基本块而暴露新的传播机会。 */
static void  optimizeFunctions(IrProgram *p)
{
    // 空程序没有函数头可读。p 指向整份 IR，下面直接修改其指令数组和有效长度。
    if (!p->size) return;
    // labels 按原标签编号访问，删除指令后编号可能稀疏。keep 每条指令只占一个字节，两个数组跨函数复用。
    size_t *labels = calloc(p->capacity, sizeof(*labels));
    unsigned char *keep = malloc(p->size);
    // 任一申请失败都统一释放，不执行末尾的优化标志赋值。
    if (!labels || !keep) goto done;
    // out 是下一条有效指令的写入位置，first 是尚未处理的函数在原数组中的起点。
    size_t out = 0;
    for (size_t first = 0; first < p->size; )
    {
        // 从函数头后面查找配对的 FUNC_END。生成器保证函数边界完整。
        size_t next = first + 1;
        while (next < p->size && p->data[next].op != IR_FUNC_END) next++;
        // 越过结束标记，得到半开区间 [first, next)。这样 n 包含函数头和函数尾。
        next++;
        // code 只是原数组中的地址。例如 first=8 时 code[0] 就是 p->data[8]。
        IrQuad *code = p->data + first;
        size_t n = next - first;
        // 函数头 arg2 是预先算好的帧字节数。除以 4 得到分析表容量，例如 t12 使用下标 3。
        size_t words = (size_t)code[0].arg2.value / 4;
        // 大数组会让帧偏移非常稀疏，避免按异常大的帧申请分析表。
        if (words <= 2000000)
        {
            // 每次处理一个函数，最多做六轮以限制编译开销。超过帧上限的函数仍会在下面原样搬移。
            for (int pass = 0; pass < 6; pass++)
            {
                // 保存本轮开始时的长度。传播原地改写操作数，后两步会压紧数组并返回新长度。
                size_t old = n;
                propagate(p, code, n, words);
                // 先剪掉不可达路径，再分析剩下的路径上哪些结果仍会被读取。
                n = controlFlow(code, n, labels, keep);
                n = eliminate(p, code, n, words, labels, keep);
                // 条数不再减少就提前停止。这是节省时间的判断，不能保证每个操作数都没有变化。
                if (n == old) break;
            }
        }
        // 例如前一个函数从 8 条缩成 5 条，当前函数就从下标 8 搬到 5。源和目标可能重叠，所以用 memmove。
        memmove(p->data + out, code, n * sizeof(*code));
        // 写入位置按新长度推进，读取位置仍按原边界推进，不能用 first += n。
        out += n;
        first = next;
    }
    // 只更新有效长度，容量不变。后端读取 optimized 决定是否启用寄存器分配等优化。
    p->size = out;
    p->optimized = 1;
done:
    // 正常执行和申请失败共用释放路径。只释放辅助表，后端还要读 p->data。
    free(keep);
    free(labels);
}

/* 只内联单个基本块的短叶函数。参数槽可以替换成对应实参，
 * 普通局部量须已被传播消除；保留真实的全局、数组和 I/O 读写。
 * 遇到循环、递归、分支、对形参重新赋值或需要独立局部数组的情形，沿用 CALL。 */
static int smallLeaf(const IrProgram *p, const IrQuad *fn)
{
    // fn 指向函数头。第 21 个位置最迟应遇到函数尾，即函数体最多 20 条。成功返回结束下标，失败返回 0。
    for (int i = 1; i <= 21; i++)
    {
        const IrQuad *q = fn + i;
        if (q->op == IR_FUNC_END) return i;
        // 提前返回需要重建出口，跳转需要重编标签，嵌套调用还要处理传参。这些情形暂不展开。
        if (q->op == IR_RETURN && q[1].op != IR_FUNC_END) return 0;
        if (q->op == IR_MARK || q->op == IR_JUMP || branch(q->op) ||
            q->op == IR_CALL || q->op == IR_ARG || q->op == IR_ZERO) return 0;
        // 允许读取形参。写入普通局部对象会依赖原栈帧，不能直接复制到调用者。
        if (q->op == IR_PARAM) continue;
        if (q->result.kind == IR_OBJECT && !p->objects[q->result.value].isGlobal) return 0;
        if (q->arg1.kind == IR_OBJECT && !p->objects[q->arg1.value].isGlobal)
        {
            // 对局部对象只接受从 PARAM 声明过的形参读取，后续才能用对应实参替换。
            if (q->op != IR_LOAD) return 0;
            int found = 0;
            for (int j = 1; j < i && fn[j].op == IR_PARAM; j++)
                if (same(fn[j].result, q->arg1)) found = 1;
            if (!found) return 0;
        }
    }
    return 0;
}

/* call 前的 ARG 已按逆序排列。实参表达式在 ARG 之前求值完毕，
 * 只替换形参的读取，不能把原来的表达式复制到每处使用点。
 * 被调函数的临时槽追加到调用者帧尾，移除原来独占的 8 字节保存区。 */
static int expandCall(const IrProgram *p, IrProgram *out, size_t entry,
                      const IrQuad *fn, int end, const IrQuad *call)
{
    // entry 指向输出数组中调用者的函数头。例如调用者帧长 32，被调函数的 t8 会移到 t32。
    int offset = out->data[entry].arg2.value - 8;
    // 撤回刚写出的 ARG，保留更早已经完成的实参计算。扩大调用者栈帧以容纳新临时量。
    out->size -= (size_t)call->arg2.value;
    out->data[entry].arg2.value = offset + fn->arg2.value;
    for (int i = 1; i < end; i++)
    {
        IrQuad q = fn[i];
        // 展开后不再有独立的传参过程，跳过 PARAM。复制四元式时同时平移输入和结果中的临时槽。
        if (q.op == IR_PARAM) continue;
        if (q.arg1.kind == IR_TEMP) q.arg1.value += offset;
        if (q.arg2.kind == IR_TEMP) q.arg2.value += offset;
        if (q.result.kind == IR_TEMP) q.result.value += offset;
        if (q.op == IR_LOAD && q.arg1.kind == IR_OBJECT && !p->objects[q.arg1.value].isGlobal)
        {
            // 在被调函数头部找到这个形参的 PARAM，并检查参数序号是否在本次调用的实参范围内。
            int j = 1;
            while (j < i && !same(fn[j].result, q.arg1)) j++;
            if (j == i || fn[j].arg1.value >= call->arg2.value) return 0;
            // 第 0 个实参紧邻 CALL，第 1 个再向前一条。直接复用已经算出的值，避免重复执行 get_int() 等操作。
            IrOperand actual = call[-1 - fn[j].arg1.value].arg1;
            // 形参宽度为一字节时仍要模拟 char 转换，其他形参用 MOVE 传值。
            q.op = q.arg2.value == 1 ? IR_TRUNC_CHAR : IR_MOVE;
            q.arg1 = actual;
            q.arg2 = (IrOperand){0};
        }
        // 内联后的 RETURN 不能退出调用者。需要返回值时写入原 CALL 的目标，否则去掉返回动作。
        if (q.op == IR_RETURN)
        {
            if (call->result.kind == IR_NONE) continue;
            q = (IrQuad){.op = IR_MOVE, .arg1 = q.arg1, .result = call->result};
        }
        if (!emitIr(out, q)) return 0;
    }
    return 1;
}

/* 先在独立数组中构建替换结果。内存不足时丢弃副本，保留原来的指令流。
 * 保留原指令表容量下界，避免删除代码后稀疏的旧标签编号超出标签表。 */
static int inlineLeaves(IrProgram *p)
{
    // leaf 按函数对象编号保存可展开函数的入口，out 暂存替换结果，原表保留到全部成功。
    const IrQuad **leaf = calloc(p->objectCount, sizeof(*leaf));
    IrProgram out = {0};
    out.data = calloc(p->capacity, sizeof(*out.data));
    out.capacity = p->capacity;
    if (!leaf || !out.data) goto fallback;
    // 先收集候选函数再扫描调用点，这样 main 也可以内联排在它后面的函数。
    for (size_t i = 0; i < p->size; i++)
    {
        const IrQuad *fn = p->data + i;
        if (fn->op == IR_FUNC_BEGIN && fn->arg1.value && smallLeaf(p, fn))
            leaf[fn->arg1.value] = fn;
    }
    size_t entry = 0;
    int changed = 0;
    for (size_t i = 0; i < p->size; i++)
    {
        const IrQuad *q = p->data + i;
        // 每遇到一个函数头就更新输出中的入口位置，便于扩展它的栈帧并估算当前体积。
        if (q->op == IR_FUNC_BEGIN) entry = out.size;
        if (q->op == IR_CALL && leaf[q->arg1.value])
        {
            const IrQuad *fn = leaf[q->arg1.value];
            int end = smallLeaf(p, fn);
            // 限制单个调用点的帧增长和长函数的代码膨胀，避免额外溢出及远跳转。
            // 分别限制被调帧大小、调用者已输出条数和合并后的帧大小。若调用者接收结果还要确认有返回值。
            if (fn->arg2.value <= 256 && out.size - entry < 880 &&
                out.data[entry].arg2.value <= 32760 - fn->arg2.value &&
                (q->result.kind == IR_NONE ||
                 (fn[end - 1].op == IR_RETURN && fn[end - 1].arg1.kind != IR_NONE)))
            {
                // 展开成功后跳过原 CALL。任何一次展开失败都放弃整个副本，避免留下半次替换。
                if (!expandCall(p, &out, entry, fn, end, q)) goto fallback;
                changed = 1;
                continue;
            }
        }
        // 普通指令和不符合限制的调用原样进入输出数组。
        if (!emitIr(&out, *q)) goto fallback;
    }
    // 没有实际变化就复用原数组。否则一次性交替指令数组的所有权，对象表和字符串表继续共用。
    if (!changed) goto fallback;
    free(leaf);
    free(p->data);
    p->data = out.data;
    p->capacity = out.capacity;
    p->size = out.size;
    return 1;
fallback:
    free(leaf);
    free(out.data);
    return 0;
}

/* 先消除被调函数里的局部中转槽，再内联一次。新出现的参数拷贝、
 * 重复的寻址运算和常量表达式交给同一套分析继续清理。 */
void optimizeIr(IrProgram *p)
{
    // p 由 main 传入。首轮按函数清理冗余，可能使原来依赖局部变量的小函数满足内联条件。
    optimizeFunctions(p);
    // 短路求值保证首轮未启用优化时跳过内联。只有真正展开了调用才再次优化，例如把实参 4 与 x+3 合成 7。
    if (p->optimized && inlineLeaves(p)) optimizeFunctions(p);
}
