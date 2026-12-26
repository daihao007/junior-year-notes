#include "ir.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* 只跟踪不会被数组指针间接修改的槽。数组形参本身是固定的指针槽，
 * 被指向的元素仍按间接访存处理。全局变量和 static 可能被别的函数改写。 */
static int localSlot(const IrProgram *p, IrOperand x)
{
    return x.kind == IR_OBJECT && !p->objects[x.value].isGlobal &&
           !p->objects[x.value].isArray;
}

static int same(IrOperand a, IrOperand b)
{
    return a.kind == b.kind && a.value == b.value;
}

static int branch(IrOpcode op)
{
    return op == IR_BRANCH_EQ || op == IR_BRANCH_NE;
}

static int pure(IrOpcode op)
{
    return op == IR_MOVE || op == IR_ADDR || op == IR_INDEX_BYTE ||
           op == IR_INDEX_WORD || op == IR_LOAD || (op >= IR_ADD && op <= IR_GE);
}

// 保留原来的结果编号，便于下一次传播及删除未使用的 MOVE。
static void replaceValue(IrQuad *q, IrOperand value)
{
    q->op = IR_MOVE;
    q->arg1 = value;
    q->arg2 = (IrOperand){0};
}

/* 先尝试常量折叠，再去掉恒等运算。避开依赖除数非零的 0/x 等变换。 */
static void simplify(IrQuad *q)
{
    IrOperand a = q->arg1, b = q->arg2;
    int n;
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
        a = q->arg1;
        b = q->arg2;
    }
    if (b.kind != IR_IMMEDIATE) return;
    if ((b.value == 0 && (q->op == IR_ADD || q->op == IR_SUB ||
                          q->op == IR_INDEX_BYTE || q->op == IR_INDEX_WORD)) ||
        (b.value == 1 && (q->op == IR_MUL || q->op == IR_DIV)))
    {
        replaceValue(q, a);
    }
    else if ((q->op == IR_MUL && b.value == 0) || (q->op == IR_MOD && b.value == 1))
    {
        replaceValue(q, (IrOperand){IR_IMMEDIATE, 0});
    }
}

/* 用指令位置记录值在哪个基本块内有效。遇到标签或跳转只需移动块起点。 */
typedef struct
{
    size_t position;
    IrOperand value;
} Known;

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
    Known *temps = calloc(words, sizeof(*temps));
    Known *slots = calloc(p->objectCount, sizeof(*slots));
    size_t *expressions = calloc(n, sizeof(*expressions));
    if (!temps || !slots || !expressions) goto done;
    size_t start = 1, memoryStart = 1;
    for (size_t i = 1; i + 1 < n; i++)
    {
        IrQuad *q = &code[i];
        if (q->op == IR_MARK) start = i;
        // 全局对象、数组和指针形参会产生别名。遇到可能写内存的调用或输入，
        // 清除所有可别名的读写记录；局部标量及已经算好的地址仍然有效。
        if (q->op == IR_CALL || q->op == IR_READ_STRING) memoryStart = i;
        q->arg1 = resolve(temps, start, q->arg1);
        q->arg2 = resolve(temps, start, q->arg2);
        if (q->op == IR_STORE)
        {
            // STORE.result 是被读取的地址，不能当作新定义的临时量。
            q->result = resolve(temps, start, q->result);
            if (!localSlot(p, q->result)) memoryStart = i;
            if (q->result.kind == IR_OBJECT)
            {
                Known *slot = &slots[q->result.value];
                *slot = (Known){i, q->arg1};
                if (q->arg2.value == 1)
                {
                    if (q->arg1.kind == IR_IMMEDIATE) slot->value.value &= 255;
                    else slot->position = 0; // 未知的高位必须经过真正的字节截断
                }
            }
        }
        else if (q->result.kind == IR_TEMP)
        {
            if (q->op == IR_LOAD && q->arg1.kind == IR_OBJECT)
            {
                const IrObject *obj = &p->objects[q->arg1.value];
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
                    if (!same(prev->arg2, q->arg2)) continue;
                    if (prev->op == IR_LOAD && same(prev->arg1, q->arg1))
                    {
                        replaceValue(q, prev->result);
                        break;
                    }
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
                if (slot->position >= start &&
                    (localSlot(p, q->arg1) || slot->position >= memoryStart))
                    replaceValue(q, slot->value);
                else *slot = (Known){i, q->result};
            }
            simplify(q);
            // char 运算可能紧跟 TRUNC_CHAR t,t。截断后 t 不再代表原表达式。
            int overwritten = code[i + 1].op == IR_TRUNC_CHAR &&
                              same(code[i + 1].result, q->result);
            if (!overwritten && pure(q->op) && q->op != IR_LOAD && q->op != IR_MOVE)
            {
                size_t key = ((size_t)q->op * 65537u + (unsigned)q->arg1.value * 1009u
                              + (unsigned)q->arg2.value) % n;
                size_t prev = expressions[key];
                const IrQuad *old = &code[prev];
                if (prev >= start && old->op == q->op && same(old->arg1, q->arg1)
                    && same(old->arg2, q->arg2))
                    replaceValue(q, old->result);
                else
                    expressions[key] = i;
            }
            temps[q->result.value / 4] = (Known){i, q->op == IR_MOVE ? q->arg1 : q->result};
        }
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
    size_t out = 0;
    for (size_t i = 0; i < n; i++)
        if (keep[i]) code[out++] = code[i];
    return out;
}

/* 折叠已知分支，将 “条件跳到下一块 + 无条件跳到另一块” 改成反向分支。
 * 然后沿顺序边、跳转边做可达性遍历，保留真正能执行的指令。 */
static size_t controlFlow(IrQuad *code, size_t n, size_t *labels, unsigned char *keep)
{
    size_t *work = calloc(n, sizeof(*work));
    if (!work) return n;
    size_t out = 1;
    for (size_t i = 1; i + 1 < n; i++)
    {
        IrQuad q = code[i];
        if (branch(q.op))
        {
            if ((q.arg1.kind == IR_IMMEDIATE && q.arg2.kind == IR_IMMEDIATE) ||
                same(q.arg1, q.arg2))
            {
                if ((q.op == IR_BRANCH_EQ) != same(q.arg1, q.arg2)) continue;
                q = (IrQuad){.op = IR_JUMP, .result = q.result};
            }
            else if (code[i + 1].op == IR_JUMP && i + 2 < n &&
                     code[i + 2].op == IR_MARK && same(code[i + 2].result, q.result))
            {
                q.op = q.op == IR_BRANCH_EQ ? IR_BRANCH_NE : IR_BRANCH_EQ;
                q.result = code[++i].result;
            }
        }
        if ((q.op == IR_JUMP || branch(q.op)) && code[i + 1].op == IR_MARK &&
            same(q.result, code[i + 1].result)) continue;
        if (q.op == IR_MARK) labels[q.result.value] = out;
        code[out++] = q;
    }
    code[out++] = code[n - 1];
    n = out;
    memset(keep, 0, n);
    size_t top = 0;
    work[top++] = 0;
    keep[0] = keep[n - 1] = 1;
    while (top)
    {
        size_t i = work[--top];
        IrQuad q = code[i];
        if (q.op == IR_JUMP || branch(q.op))
        {
            size_t next = labels[q.result.value];
            if (!keep[next]) work[top++] = next;
            keep[next] = 2; // 还有跳转引用此标签
        }
        if (q.op != IR_JUMP && q.op != IR_RETURN && !keep[i + 1])
        {
            keep[i + 1] = 1;
            work[top++] = i + 1;
        }
    }
    for (size_t i = 1; i + 1 < n; i++)
        if (code[i].op == IR_MARK && keep[i] != 2) keep[i] = 0;
    free(work);
    return compact(code, n, keep);
}

// 活跃集合只包含本函数中直接读写的局部槽。每个标签存一行位图。
static int live(const uint64_t *bits, size_t id)
{
    return (bits[id / 64] >> (id % 64)) & 1;
}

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
    size_t *id = calloc(p->objectCount, sizeof(*id));
    unsigned char *needed = calloc(words, 1);
    uint64_t *sets = NULL;
    if (!id || !needed) goto done;
    size_t rows = 1, count = 0;
    for (size_t i = 1; i + 1 < n; i++)
    {
        IrQuad q = code[i];
        if (q.op == IR_MARK) labels[q.result.value] = rows++;
        IrOperand x = q.op == IR_LOAD ? q.arg1 : q.result;
        if (localSlot(p, x) && !id[x.value]) id[x.value] = ++count;
    }
    size_t stride = count / 64 + 1;
    if (rows > 4000000 / stride) goto done; // 极大函数保守保留原指令
    sets = calloc(rows * stride, sizeof(*sets));
    if (!sets) goto done;
    uint64_t *now = sets;
    size_t bytes = stride * sizeof(*sets);
    int changed;
    do
    {
        memset(now, 0, bytes);
        changed = 0;
        for (size_t i = n - 2; i > 0; i--)
        {
            IrQuad q = code[i];
            if (q.op == IR_RETURN) memset(now, 0, bytes);
            if (q.op == IR_MARK || q.op == IR_JUMP || branch(q.op))
            {
                uint64_t *target = sets + labels[q.result.value] * stride;
                if (q.op == IR_MARK)
                {
                    if (memcmp(target, now, bytes)) changed = 1;
                    memcpy(target, now, bytes);
                }
                else if (q.op == IR_JUMP) memcpy(now, target, bytes);
                else for (size_t j = 0; j < stride; j++) now[j] |= target[j];
            }
            if (q.op == IR_LOAD && localSlot(p, q.arg1))
                update(now, id[q.arg1.value], 1);
            if ((q.op == IR_STORE || q.op == IR_PARAM) && localSlot(p, q.result))
            {
                // 值在下次被覆盖或函数退出前无人读取，就可以删除此次写入。
                keep[i] = (unsigned char)live(now, id[q.result.value]);
                update(now, id[q.result.value], 0);
            }
            else keep[i] = 1;
        }
    } while (changed);

    keep[0] = keep[n - 1] = 1;
    for (size_t i = n - 2; i > 0; i--)
    {
        IrQuad q = code[i];
        if (!keep[i]) continue;
        if (q.result.kind == IR_TEMP)
        {
            size_t dest = q.result.value / 4;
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
                    code[i].result = (IrOperand){0};
                }
                // 先杀死定义，再标记输入，处理 TRUNC_CHAR t, -, t。
                needed[dest] = 0;
            }
        }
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
static void optimizeFunctions(IrProgram *p)
{
    if (!p->size) return;
    size_t *labels = calloc(p->capacity, sizeof(*labels));
    unsigned char *keep = malloc(p->size);
    if (!labels || !keep) goto done;
    size_t out = 0;
    for (size_t first = 0; first < p->size; )
    {
        size_t next = first + 1;
        while (next < p->size && p->data[next].op != IR_FUNC_END) next++;
        next++;
        IrQuad *code = p->data + first;
        size_t n = next - first;
        size_t words = (size_t)code[0].arg2.value / 4;
        // 大数组会让帧偏移非常稀疏，避免按异常大的帧申请分析表。
        if (words <= 2000000)
        {
            for (int pass = 0; pass < 6; pass++)
            {
                size_t old = n;
                propagate(p, code, n, words);
                n = controlFlow(code, n, labels, keep);
                n = eliminate(p, code, n, words, labels, keep);
                if (n == old) break;
            }
        }
        memmove(p->data + out, code, n * sizeof(*code));
        out += n;
        first = next;
    }
    p->size = out;
    p->optimized = 1;
done:
    free(keep);
    free(labels);
}

/* 只内联单个基本块的短叶函数。参数槽可以替换成对应实参，
 * 普通局部量须已被传播消除；保留真实的全局、数组和 I/O 读写。
 * 遇到循环、递归、分支、对形参重新赋值或需要独立局部数组的情形，沿用 CALL。 */
static int smallLeaf(const IrProgram *p, const IrQuad *fn)
{
    for (int i = 1; i <= 21; i++)
    {
        const IrQuad *q = fn + i;
        if (q->op == IR_FUNC_END) return i;
        if (q->op == IR_RETURN && q[1].op != IR_FUNC_END) return 0;
        if (q->op == IR_MARK || q->op == IR_JUMP || branch(q->op) ||
            q->op == IR_CALL || q->op == IR_ARG || q->op == IR_ZERO) return 0;
        if (q->op == IR_PARAM) continue;
        if (q->result.kind == IR_OBJECT && !p->objects[q->result.value].isGlobal) return 0;
        if (q->arg1.kind == IR_OBJECT && !p->objects[q->arg1.value].isGlobal)
        {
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
    int offset = out->data[entry].arg2.value - 8;
    out->size -= (size_t)call->arg2.value;
    out->data[entry].arg2.value = offset + fn->arg2.value;
    for (int i = 1; i < end; i++)
    {
        IrQuad q = fn[i];
        if (q.op == IR_PARAM) continue;
        if (q.arg1.kind == IR_TEMP) q.arg1.value += offset;
        if (q.arg2.kind == IR_TEMP) q.arg2.value += offset;
        if (q.result.kind == IR_TEMP) q.result.value += offset;
        if (q.op == IR_LOAD && q.arg1.kind == IR_OBJECT && !p->objects[q.arg1.value].isGlobal)
        {
            int j = 1;
            while (j < i && !same(fn[j].result, q.arg1)) j++;
            if (j == i || fn[j].arg1.value >= call->arg2.value) return 0;
            IrOperand actual = call[-1 - fn[j].arg1.value].arg1;
            q.op = q.arg2.value == 1 ? IR_TRUNC_CHAR : IR_MOVE;
            q.arg1 = actual;
            q.arg2 = (IrOperand){0};
        }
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
    const IrQuad **leaf = calloc(p->objectCount, sizeof(*leaf));
    IrProgram out = {0};
    out.data = calloc(p->capacity, sizeof(*out.data));
    out.capacity = p->capacity;
    if (!leaf || !out.data) goto fallback;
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
        if (q->op == IR_FUNC_BEGIN) entry = out.size;
        if (q->op == IR_CALL && leaf[q->arg1.value])
        {
            const IrQuad *fn = leaf[q->arg1.value];
            int end = smallLeaf(p, fn);
            // 限制单个调用点的帧增长和长函数的代码膨胀，避免额外溢出及远跳转。
            if (fn->arg2.value <= 256 && out.size - entry < 880 &&
                out.data[entry].arg2.value <= 32760 - fn->arg2.value &&
                (q->result.kind == IR_NONE ||
                 (fn[end - 1].op == IR_RETURN && fn[end - 1].arg1.kind != IR_NONE)))
            {
                if (!expandCall(p, &out, entry, fn, end, q)) goto fallback;
                changed = 1;
                continue;
            }
        }
        if (!emitIr(&out, *q)) goto fallback;
    }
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
    optimizeFunctions(p);
    if (p->optimized && inlineLeaves(p)) optimizeFunctions(p);
}
