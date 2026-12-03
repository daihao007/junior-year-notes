# MIPS 代码生成实验逐函数讲解

这份讲解对应 `词法分析` 目录中的 C 编译器。先读符号、操作数和栈帧，再按源码顺序读 `ir.c`、`ir_gen.c` 和 `mips.c` 的 **66 个函数**。最后用一个跑过课程版 MARS 的例子，从编译器的 `main` 追到汇编里的 `main:`。

阅读函数时，从代码块中的 **【逐句】** 开始。注记放在它解释的语句上方，直接指出传入值、当前分支与写回结果。关键函数另附一份手推记录，可以看到每个变量怎样沿真实的样例变化。

## 目录

1. [先看懂 IR 的常量和结构体](#ir-model)
2. [ir.c：12 个 IR 容器与输出函数](#ir-c)
3. [ir_gen.c：41 个语法树翻译函数](#ir-gen-c)
4. [mips.c：13 个目标代码翻译函数](#mips-c)
5. [现场容易混淆的概念](#review)
6. [从代码生成入口走完一次完整调用](#end-to-end)

<a id="ir-model"></a>
## 1. 先看懂 IR 的常量和结构体

### 1.1 从语义实验到代码生成，实际加了什么

最初先做了一个最小闭环。`printf("Hello MIPS\n");` 和 `return 0;` 进入语法树，生成 `FUNC_BEGIN`、`PRINT_STRING`、`RETURN`，再变成 MARS 能运行的汇编。扩展时依次解决三个问题：

1. **引用哪个声明。** 语义分析在定义和使用处的标识符节点写入 `symbolId`。例如 `registerDefinition`、`analyzeFunction` 在登记成功后写编号，`resolveIdentifier` 在沿作用域查找成功后把同一个编号写入使用处。编号等于符号表下标加一，`0` 留作未绑定。符号表扩容可能移动数组，但下标保持有效。退出作用域时，已有符号条目仍保存在表中，供 IR 生成使用。
2. **读写发生在哪里。** `generateDefinition` 和 `generateFunction` 根据符号类型给源程序对象安排存储，结果记在 `IrObject`。对标识符的引用通过 `symbolId` 取得同编号的对象表项。
3. **执行顺序怎么表达。** `generateExpression`、`generateStatement` 等沿语法树发四元式。数组下标变成地址计算，函数调用变成传参与返回，控制流变成标签和跳转。`writeMips` 再逐条选指令。

`symbolId`、`scopeId`、帧内偏移各管一件事。`scopeId` 表示哪个作用域，`symbolId` 标识哪个定义，帧内偏移表示这个定义在其函数帧内占据的位置。两个同名的局部变量可能属于不同作用域，语义分析会给它们不同的 `symbolId`。

### 1.2 先分开编译器内存和目标程序内存

| 概念 | 在你的代码里怎么理解 |
| --- | --- |
| 地址与指针 | 地址标识内存位置。C 的 `unsigned char *bytes` 保存缓冲区的起始地址。MIPS 的 `$fp + 28` 则是目标程序运行时的地址。 |
| 缓冲区 | 一段用于存放数据的内存。`decodeString` 在编译器的堆上建立格式串缓冲区。SysY 的 `char input[13]` 可以用目标程序栈里的 13 个字节保存读入内容。 |
| 容量与有效长度 | `decodeString` 为原文本 `"x=%d\n"` 申请 8 字节，解码后只有 5 个有效字节。程序依据 `length` 读取有效部分。 |
| 栈、栈帧、栈槽 | 栈管理调用。一帧对应一次函数调用。槽是帧内为某个变量、临时值或保存寄存器而划出的空间。 |
| `$sp`、`$fp` | `$sp` 随分配、回收、实参入栈而移动。`$fp` 为当前函数的槽提供固定基准。`12($fp)` 表示从基准往后 12 字节。 |
| `.data` 与 `.text` | `.data` 装字符串、全局和静态对象。`.text` 装可执行的 MIPS 指令。`str_0` 指向数据，`L0:` 标记指令位置。 |
| 寄存器 | `$t0`、`$t1` 暂存运算输入或结果。`$a0`、`$a1` 向 syscall 传参。`$v0` 放服务号，也用于接收读取结果和普通函数返回值。`$ra` 保存返回地址。 |

`reserveFrame` 在编译时只计算相对偏移，运行时的地址由 MIPS 指令根据当时的 `$fp` 算出。IR 的 `t12` 表示栈槽偏移 `12`，MIPS 的 `$t0` 表示机器寄存器。`sw $t0, 12($fp)` 把寄存器里的值写到这个栈槽。

### 1.3 `IrOperandKind` 的全部 7 个常量

一个 `IrOperand` 有 `kind`、`value` 两个字段。先查 `kind`，才能解释 `value`。

| `kind` | `value` 的含义 | 在 `ir.txt` 里的例子 |
| --- | --- | --- |
| `IR_NONE` | 该字段空置，通常填 `0` | `-` |
| `IR_IMMEDIATE` | 立即数本身 | `42` |
| `IR_FUNCTION` | 函数编号，`0` 专用于主函数，普通函数用符号编号 | `f0`、`f8` |
| `IR_STRING` | 字符串表下标，从 `0` 起 | `s0` 查 `strings[0]` |
| `IR_OBJECT` | 对象表下标，和标识符的 `symbolId` 一致 | `v11` 查 `objects[11]` |
| `IR_TEMP` | 当前函数栈帧中的字节偏移 | `t44` 对应 `44($fp)` |
| `IR_LABEL` | 供跳转使用的标签编号 | `L2`，汇编中定义为 `L2:` |

例如 `{IR_IMMEDIATE, 8}` 是数值 8，`{IR_OBJECT, 8}` 引用对象表第 8 项，`{IR_TEMP, 8}` 引用当前帧的偏移 8。对象表的 `v8` 可能指向任意分配出的偏移或数据段标签。

### 1.4 `IrOpcode` 的全部操作码

下表用 `A`、`B` 表示输入值，`T` 表示结果槽，`P` 表示可读写地址或对象，`L` 表示目标标签。四元式总是按 `(op, arg1, arg2, result)` 排列，具体含义由操作码解释。比如 `STORE` 的 `result` 字段充当**写入目标**。

| 枚举 | 在 `ir.txt` 里怎么读 | 字段和语义 |
| --- | --- | --- |
| `IR_FUNC_BEGIN` | `(FUNC_BEGIN, f0, 72, -)` | `arg1` 是函数编号，`arg2` 是栈帧总字节数。 |
| `IR_FUNC_END` | `(FUNC_END, f0, -, -)` | 结束该函数，后端生成统一尾声。 |
| `IR_PARAM` | `(PARAM, 0, -, v9)` | 把第 0 个传入参数复制到形参槽 `v9`。 |
| `IR_ARG` | `(ARG, t40, -, -)` | 将已算出的一个实参压栈。每个参数占四字节。 |
| `IR_CALL` | `(CALL, f8, 1, t44)` | 调用函数 `f8`，带 1 个实参，返回值进 `t44`。空结果表示 `void` 调用。 |
| `IR_RETURN` | `(RETURN, t16, -, -)` | 返回 `arg1` 中的值。空操作数对应无值返回。 |
| `IR_MOVE` | `(MOVE, 12, -, T)` | 把 `arg1` 的值拷入 `T`，常量折叠会生成它。 |
| `IR_ADDR` | `(ADDR, v10, -, T)` | 求对象 `v10` 的存储地址，写入 `T`。 |
| `IR_INDEX_BYTE` | `(INDEX_BYTE, A, B, T)` | 算 `A + B`，适用于 1 字节元素。 |
| `IR_INDEX_WORD` | `(INDEX_WORD, A, B, T)` | 算 `A + 4×B`，适用于 4 字节元素。 |
| `IR_ZERO` | `(ZERO, v10, 8, -)` | 从指定对象起清零 8 个字节，后端根据对象宽度选择写字节或字。 |
| `IR_LOAD` | `(LOAD, P, 4, T)` | 从 `P` 读指定宽度的值存入 `T`。宽度 1 用零扩展读取。 |
| `IR_STORE` | `(STORE, A, 4, P)` | 把 `A` 按指定宽度写到 `P`。 |
| `IR_ADD` | `(ADD, A, B, T)` | 加法 `A + B`。 |
| `IR_SUB` | `(SUB, A, B, T)` | 减法 `A - B`。一元取负可用 `0 - x`。 |
| `IR_MUL` | `(MUL, A, B, T)` | 乘法 `A × B`。后端取乘积低 32 位。 |
| `IR_DIV` | `(DIV, A, B, T)` | 有符号整数除法，获取商。 |
| `IR_MOD` | `(MOD, A, B, T)` | 有符号整数除法，获取余数。 |
| `IR_TRUNC_CHAR` | `(TRUNC_CHAR, A, -, T)` | 保留 `A` 的低 8 位，得到实验里的无符号 `char`。 |
| `IR_EQ` | `(EQ, A, B, T)` | `A == B`，结果为 `0` 或 `1`。 |
| `IR_NE` | `(NE, A, B, T)` | `A != B`。 |
| `IR_LT` | `(LT, A, B, T)` | `A < B`。 |
| `IR_LE` | `(LE, A, B, T)` | `A <= B`。 |
| `IR_GT` | `(GT, A, B, T)` | `A > B`。 |
| `IR_GE` | `(GE, A, B, T)` | `A >= B`。 |
| `IR_MARK` | `(LABEL, -, -, L)` | 在当前指令位置定义 `L`。 |
| `IR_JUMP` | `(JUMP, -, -, L)` | 无条件跳到 `L`。 |
| `IR_BRANCH_EQ` | `(BRANCH_EQ, A, B, L)` | 若两个值相等则跳到 `L`。 |
| `IR_BRANCH_NE` | `(BRANCH_NE, A, B, L)` | 若两个值不等则跳到 `L`。 |
| `IR_READ_INT` | `(READ_INT, -, -, T)` | 读取整数，结果进入 `T`。 |
| `IR_READ_CHAR` | `(READ_CHAR, -, -, T)` | 读取字符，将低 8 位保存到 `T`。 |
| `IR_READ_STRING` | `(READ_STRING, P, A, -)` | 读取字符串，`arg1` 是缓冲区地址，`arg2` 是最大长度。 |
| `IR_PRINT_INT` | `(PRINT_INT, A, -, -)` | 打印整数值。 |
| `IR_PRINT_CHAR` | `(PRINT_CHAR, A, -, -)` | 打印一个字符。 |
| `IR_PRINT_STRING` | `(PRINT_STRING, s0, -, -)` | 打印以零结尾的字符串。`arg1` 可引用字符串表，也可携带字符数组的地址。 |

`&&` 和 `||` 的短路通过 `BRANCH_NE`、`JUMP` 和 `LABEL` 的组合表达。编译器会生成两侧的代码，运行时的跳转决定右侧是否执行。

### 1.5 其他常量与记录

| 类型或字段 | 含义 |
| --- | --- |
| `TYPE_INT`、`TYPE_CHAR` | 整数和字符。对象宽度分别为 4、1 字节。字符运算值保持在 `0～255`。 |
| `TYPE_INT_ARRAY`、`TYPE_CHAR_ARRAY` | 一维数组，元素宽度分别为 4、1 字节。作为实参传入的是基址。 |
| `TYPE_VOID`、`TYPE_ERROR` | 无值结果与分析失败。前者可用于正确的调用表达式语句，后者用于停止或传播失败。 |
| `SYMBOL_VAR`、`SYMBOL_CONST` | 普通变量与常量。常量表达式可以从对象的初值表求值。 |
| `SYMBOL_STATIC_VAR`、`SYMBOL_FUNC` | 静态存储对象与函数。局部 `static` 也在数据段。函数签名另有参数类型和数目。 |
| `IrQuad` | `op`、`arg1`、`arg2`、`result`，即一条四元式。 |
| `IrString` | `bytes` 是有效字节的缓冲区，`length` 是有效长度。`IrProgram` 字符串表拥有其副本。后端输出 `.byte 0` 补终止字节。 |
| `IrObject` | `isGlobal` 控制数据段或栈帧，`isArrayParameter` 区分槽里是否存数组地址。`offset` 是帧内偏移，`width` 是单项宽度，`length` 是项数，`initial` 和 `initialCount` 记录需要保存的显式初值。 |
| `IrProgram` | `data` 是指令表，`strings` 是字符串表，`objects` 是对象表。`writeIr` 和 `writeMips` 读的是同一份内存里的 IR。 |
| `Value` | 生成器内部的 `operand + type`。同一个立即数 `65` 可以带 `TYPE_INT` 或 `TYPE_CHAR`，后续处理依据类型选择。 |
| `Generator` | 持有符号表、IR 容器、帧内偏移计数、全局标签计数、失败标志，以及当前 `break` 和 `continue` 的目标。 |
| `MipsWriter` | 持有输出流和 IR，额外记录当前函数编号及帧大小，给 `PARAM` 和尾声使用。 |

帧内整数和地址用 4 字节，字符对象用 1 字节，普通临时槽和参数字统一为 4 字节。每次翻译函数把 `frameBytes` 从 8 开始，预留旧 `$fp` 和 `$ra` 的位置，最终帧大小按 8 字节向上对齐。普通函数实际写入这两个保存槽，主函数借助 syscall 结束。MIPS 常规访存的立即数偏移是有符号 16 位，超过范围时后端先算完整地址。

| syscall | 本实验用途 | 主要参数和结果 |
| --- | --- | --- |
| `1` | 打印整数 | `$a0` 为值 |
| `4` | 打印字符串 | `$a0` 为零结尾字符串地址 |
| `5` | 读整数 | `$v0` 返回值 |
| `8` | 读字符串 | `$a0` 为缓冲区地址，`$a1` 为长度 |
| `10` | 主函数退出目标程序 | 以服务号启动退出 |
| `11` | 打印字符 | `$a0` 为字符值 |
| `12` | 读字符 | `$v0` 返回字符，再取低 8 位 |

下面的函数说明均以实际 C 源码为准。例子中的固定标签、偏移或对象编号随输入程序而变；写有「假设」的地址用于手算。最后一节的编号来自本机重编并由课程版 MARS 运行的实际样例。

<a id="ir-c"></a>
## 2. ir.c：四元式容器、输出与优化

本节按 `ir.c` 中的定义顺序排列。点击函数名可以直接跳到源码和例子。

- **容器、字符串表与分配**　[initIrProgram](#fn-initIrProgram) · [growArray](#fn-growArray) · [emitIr](#fn-emitIr) · [addIrString](#fn-addIrString)
- **编译期运算与优化**　[signedWord](#fn-signedWord) · [evaluateIrOperation](#fn-evaluateIrOperation) · [optimizeIr](#fn-optimizeIr)
- **调试输出和释放**　[getIrOpcodeName](#fn-getIrOpcodeName) · [writeIrOperand](#fn-writeIrOperand) · [writeIrData](#fn-writeIrData) · [writeIr](#fn-writeIr) · [freeIrProgram](#fn-freeIrProgram)

### 2.1 容器、字符串表与分配

<a id="fn-initIrProgram"></a>
#### 01. initIrProgram

`词法分析/ir.c:12`

初始化调用者传入的 `IrProgram *program`。函数返回 `void`。

~~~c
void initIrProgram(IrProgram *program)
{
    // 【逐句】program 是 main 传进来的 &ir。这里写的是 *program，所以置零的是那整个 IrProgram，
    // 【逐句】ir.size、stringCount、objectCount 现在都为 0。
    *program = (IrProgram){0};
}
~~~

**例子**

编译器 `main` 声明局部变量 `IrProgram ir` 后调用 `initIrProgram(&ir)`。此时还没有任何四元式，`ir.size == 0`。

<a id="fn-growArray"></a>
#### 02. growArray

`词法分析/ir.c:22`

扩容通用数组。`data` 为原指针，`capacity` 指向容量字段，`itemSize` 是单项字节数。成功返回新指针，分配失败或计算将溢出时返回 `NULL`。

~~~c
static void *growArray(void *data, size_t *capacity, size_t itemSize)
{
    // 【逐句】接下来要算 2 × 原容量 × 单项字节数。把右侧先除以 itemSize 和 2，
    // 【逐句】就能在实际乘法前检查是否越界。
    if (*capacity > SIZE_MAX / itemSize / 2)
    {
        return NULL;
    }

    // 【逐句】旧容量为 0 时先留 16 项。比如已装满 16 条四元式，next 算出 32。
    size_t next = *capacity == 0 ? 16 : *capacity * 2;
    // 【逐句】realloc 接的是字节数，所以 32 个槽要乘 sizeof(IrQuad)。它的返回值另存，
    // 【逐句】可能与旧地址不同。
    void *larger = realloc(data, next * itemSize);
    if (larger != NULL)
    {
        // 【逐句】capacity 是指向字段的指针。这一行在 realloc 成功的分支里，把调用者原来的容量写成
        // 【逐句】32。
        *capacity = next;
    }
    return larger;
}
~~~

**例子**

指令表已有 16 条且容量也是 16。追加第 17 条时申请 `32 * sizeof(IrQuad)` 字节；扩容失败时，原数组和容量仍可供清理。

<a id="fn-emitIr"></a>
#### 03. emitIr

`词法分析/ir.c:42`

把 `quad` 追加到 `program` 的指令表。返回 `1` 表示成功，`0` 表示扩容失败。

~~~c
int emitIr(IrProgram *program, IrQuad quad)
{
    // 【逐句】size 数实际指令，capacity 数预留的槽。两者都为 16 时，合法的 0～15 已占完，需要扩容。
    if (program->size == program->capacity)
    {
        IrQuad *larger = growArray(program->data, &program->capacity, sizeof(IrQuad));
        if (larger == NULL)
        {
            return 0;
        }
        // 【逐句】扩容成功后把新指针交回 program。失败分支先返回 0，原来的 data 和 size
        // 【逐句】还可用于清理。
        program->data = larger;
    }

    // 【逐句】如果 size 原为 3，先用下标 3 写入 quad，再把 size 加成 4。
    program->data[program->size++] = quad;
    return 1;
}
~~~

**例子**

旧 `size == 3` 时追加 `(MUL, 3, 4, t12)`，这条指令存进 `data[3]`，`size` 变成 `4`。

<a id="fn-addIrString"></a>
#### 04. addIrString

`词法分析/ir.c:64`

登记 `bytes` 起始处的 `length` 个有效字节。`id` 是输出参数，接收字符串编号。返回 `1` 表示成功，`0` 表示编号或分配出错。

~~~c
int addIrString(IrProgram *program, const unsigned char *bytes, size_t length, int *id)
{
    // 【逐句】旧 stringCount 就是准备发给 sN 的编号，必须能存进 int。这个判断保护后面的强制转换。
    if (program->stringCount > (size_t)INT_MAX)
    {
        return 0;
    }
    // 表容量按 IrString 项数计算，每项只记录字节指针和长度。
    // 【逐句】这里扩的是 IrString 表项。空表第一次增加到 16 项，每项只有 bytes 指针和 length。
    if (program->stringCount == program->stringCapacity)
    {
        IrString *larger = growArray(
            program->strings, &program->stringCapacity, sizeof(IrString));
        if (larger == NULL)
        {
            return 0;
        }
        program->strings = larger;
    }

    // 文本片段按长度保存，可能来自格式串中间。MIPS 后端另加终止零。
    // 【逐句】假设 bytes 指向格式串开头的 x=，length 是 2。这里另申请两字节，
    // 【逐句】不借用原格式串里的地址。
    unsigned char *copy = malloc(length == 0 ? 1 : length);
    if (copy == NULL)
    {
        return 0;
    }
    // 【逐句】从 bytes 开始只复制 2 字节，得到 120、61。后面的 %d 和换行不在本次复制范围内。
    memcpy(copy, bytes, length);
    // 用旧计数作下标和输出编号，登记完成后空间才算已用。
    // 【逐句】若旧计数为 0，就通过 &id 指向的 int 把编号 0 写回 emitText 的局部变量。
    *id = (int)program->stringCount;
    // 【逐句】用旧下标 0 存入 {copy, 2}，再把计数加成 1。登记的指针指向独立副本。
    program->strings[program->stringCount++] = (IrString){copy, length};
    // 【逐句】1 表示调用成功。调用者已经通过 *id 得到字符串编号 0，随后可以生成 PRINT_STRING s0。
    return 1;
}
~~~

**手推一次。** `generatePrintf` 从解码缓冲区 `[120,61,37,100,10]` 取前两字节，`emitText` 调用 `addIrString(program,text,2,&id)`。假设字符串表原来为空。

| 走到哪一句 | 变量或内存变化 |
| --- | --- |
| `growArray` | `stringCapacity=16`，为 16 个 `IrString` 表项留位。 |
| `malloc(2)` → `memcpy(copy,bytes,2)` | `copy` 指向新缓冲区，内容为 `[120,61]`。原来的五字节缓冲区仍独立存在。 |
| `*id = (int)program->stringCount` | 调用者局部变量 `id=0`。 |
| `program->strings[program->stringCount++] = (IrString){copy, length}` | `strings[0]={copy,2}`，`stringCount=1`。 |
| `return 1` | `emitText` 得到成功状态，然后用编号 0 生成 `(PRINT_STRING, s0, -, -)`。 |

后续 `free(format.bytes)` 释放原来的五字节缓冲区。`strings[0].bytes` 仍指向新申请的两字节，直到 `freeIrProgram` 才释放。

### 2.2 编译期运算与优化

<a id="fn-signedWord"></a>
#### 05. signedWord

`词法分析/ir.c:99`

把 `uint32_t word` 的 32 位位模式解释成目标的有符号 `int`，返回其值。

~~~c
static int signedWord(uint32_t word)
{
    // 【逐句】例如 word=123，位模式代表非负整数，直接转换成相同数值。
    if (word <= INT32_MAX)
    {
        return (int)word;
    }
    // 【逐句】假设 word=0xFFFFFFFF，括号内的差为 0，结果为 -1。即使原 word 很大，被转成 int
    // 【逐句】的是可表示的差，而不是整个 word。
    return -1 - (int)(UINT32_MAX - word);
}
~~~

**例子**

`0xFFFFFFFF` 与 `UINT32_MAX` 的距离为 `0`，结果是 `-1`。这也让 `evaluateIrOperation` 可以用无符号计算保留加减乘的低 32 位。

<a id="fn-evaluateIrOperation"></a>
#### 06. evaluateIrOperation

`词法分析/ir.c:113`

在编译期执行 `op`。`left`、`right` 是数值，`result` 指向接收结果的 `int`。返回 `1` 表示支持且成功，`0` 表示无法求值。

~~~c
int evaluateIrOperation(IrOpcode op, int left, int right, int *result)
{
    switch (op)
    {
        // 【逐句】先按无符号 32 位计算，signedWord 再解释结果，避免在编译器的 C
        // 【逐句】代码里触发有符号加法溢出。减、乘使用同样的位模式处理。
        case IR_ADD: *result = signedWord((uint32_t)left + (uint32_t)right); return 1;
        case IR_SUB: *result = signedWord((uint32_t)left - (uint32_t)right); return 1;
        case IR_MUL: *result = signedWord((uint32_t)left * (uint32_t)right); return 1;
        case IR_DIV:
        case IR_MOD:
            // 【逐句】这里保护下面的 C 除法与取模。例如右操作数为 0 时返回 0，调用者不会使用
            // 【逐句】*result。
            if (right == 0 || (left == INT32_MIN && right == -1))
            {
                return 0;
            }
            // 【逐句】例如 left=13、right=4。IR_DIV 写回商 3，IR_MOD 写回余数 1。
            *result = op == IR_DIV ? left / right : left % right;
            return 1;
        // 【逐句】255 的低八位全是 1。300 按位与这个掩码后得到 44。
        case IR_TRUNC_CHAR: *result = left & 255; return 1;
        case IR_EQ: *result = left == right; return 1;
        case IR_NE: *result = left != right; return 1;
        // 【逐句】2 < 5 时 C 比较得到 1，通过指针写入 result。其他比较对应表中的各自关系。
        case IR_LT: *result = left < right; return 1;
        case IR_LE: *result = left <= right; return 1;
        case IR_GT: *result = left > right; return 1;
        case IR_GE: *result = left >= right; return 1;
        // 【逐句】遇到 LOAD、CALL 之类没有本地求值规则的操作码，返回 0，避免折叠有运行时作用的指令。
        default: return 0;
    }
}
~~~

**例子**

`evaluateIrOperation(IR_MUL, 3, 4, &value)` 返回 `1` 并把 `12` 写进 `value`。把 `op` 换成 `IR_DIV` 且 `right=0` 时返回 `0`。

<a id="fn-optimizeIr"></a>
#### 07. optimizeIr

`词法分析/ir.c:144`

就地折叠 `program` 内可安全求值的立即数运算。函数返回 `void`。

~~~c
void optimizeIr(IrProgram *program)
{
    for (size_t i = 0; i < program->size; i++)
    {
        // 【逐句】这里拿的是原指令的地址，下面通过 quad 改写会直接反映到 program->data[i]。
        IrQuad *quad = &program->data[i];
        int result;
        // 【逐句】MUL 3,4 的两个输入都是立即数。ADD 2,t12 的第二项是栈槽，
        // 【逐句】所以这个条件会把它留给运行时。
        if (quad->arg1.kind == IR_IMMEDIATE &&
            (quad->arg2.kind == IR_IMMEDIATE || quad->op == IR_TRUNC_CHAR) &&
            evaluateIrOperation(quad->op, quad->arg1.value, quad->arg2.value, &result))
        {
            // 【逐句】求值成功后把 MUL 改成 MOVE，第一输入改成数值 12，第二输入清空。result 仍然是
            // 【逐句】t12。
            quad->op = IR_MOVE;
            quad->arg1 = (IrOperand){IR_IMMEDIATE, result};
            quad->arg2 = (IrOperand){IR_NONE, 0};
        }
    }
}
~~~

**例子**

实际运行 `--opt` 时，样例中的 `(MUL, 3, 4, t12)` 变成 `(MOVE, 12, -, t12)`。`(ADD, 2, t12, t16)` 仍在，因为这一趟未把临时槽中的值传播到使用处。

### 2.3 调试输出和释放

<a id="fn-getIrOpcodeName"></a>
#### 08. getIrOpcodeName

`词法分析/ir.c:165`

根据合法操作码 `op` 返回打印用的静态字符串指针。

~~~c
static const char *getIrOpcodeName(IrOpcode op)
{
    static const char *const names[] = {
        // 【逐句】方括号里的枚举值指定数组下标。IR_FUNC_BEGIN 那一格指向字符串 FUNC_BEGIN。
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
    // 【逐句】传入 IR_MARK 会读到对应的 LABEL 字符串，供调试输出使用。
    return names[op];
}
~~~

**例子**

传入 `IR_MARK` 返回 `LABEL`，因此文字 IR 里用 `LABEL` 显示它。

<a id="fn-writeIrOperand"></a>
#### 09. writeIrOperand

`词法分析/ir.c:189`

把 `operand` 显示到调用者打开的 `FILE *output`。函数返回 `void`。

~~~c
static void writeIrOperand(FILE *output, IrOperand operand)
{
    // 【逐句】value=11 还不够确定含义。IR_OBJECT 分支打印 v11，IR_TEMP 打印 t11，IR_IMMEDIATE 打印
    // 【逐句】11，IR_NONE 打印短横线。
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
~~~

**例子**

`{IR_OBJECT, 11}` 打印成 `v11`；`{IR_TEMP, 11}` 打印为 `t11`；`{IR_IMMEDIATE, 11}` 打印为 `11`。

<a id="fn-writeIrData"></a>
#### 10. writeIrData

`词法分析/ir.c:208`

在 `output` 中附加 `program` 的字符串和对象信息，方便调试时反查编号。

~~~c
static void writeIrData(FILE *output, const IrProgram *program)
{
    if (program->stringCount > 0)
    {
        fputs("\n# Strings (bytes, excluding terminator)\n", output);
    }
    for (size_t i = 0; i < program->stringCount; i++)
    {
        // 【逐句】i=0 时取字符串 s0。若 length=2，内层循环只打印那两个字节，例如 120 和 61。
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
        // 【逐句】对象表按符号编号分配，某些编号对应函数等不占对象空间的条目。
        // 【逐句】宽度未设置的表项就跳过。
        if (object->width == 0)
        {
            continue;
        }
        if (!heading)
        {
            fputs("\n# Objects\n", output);
            heading = 1;
        }
        // 【逐句】全局和静态对象印 data 与显式初值。自动局部对象则印 frame+偏移，例如 v11 的
        // 【逐句】frame+28 width=4 length=1。
        if (object->isGlobal)
        {
            fprintf(output, "v%d: data width=%d length=%d initial:", (int)i,
                    object->width, object->length);
            for (size_t j = 0; j < object->initialCount; j++)
            {
                fprintf(output, " %d", object->initial[j]);
            }
        }
        else
        {
            fprintf(output, "v%d: frame+%d width=%d length=%d%s", (int)i,
                    object->offset, object->width, object->length,
                    object->isArrayParameter ? " array-parameter" : "");
        }
        fputc('\n', output);
    }
}
~~~

**例子**

实测记录 `s0: 120 61` 对应文本 `x=`，`v11: frame+28 width=4 length=1` 对应一个在 `$fp+28` 的 `int` 标量。

<a id="fn-writeIr"></a>
#### 11. writeIr

`词法分析/ir.c:262`

向已打开的 `output` 打印 `program`。返回值反映输出流的写入状态。

~~~c
int writeIr(FILE *output, const IrProgram *program)
{
    for (size_t i = 0; i < program->size; i++)
    {
        const IrQuad *quad = &program->data[i];
        // 【逐句】先写操作名和第一个分隔符，再依次写 arg1、arg2、result，形成一行四元式。
        fprintf(output, "(%s, ", getIrOpcodeName(quad->op));
        writeIrOperand(output, quad->arg1);
        fputs(", ", output);
        writeIrOperand(output, quad->arg2);
        fputs(", ", output);
        writeIrOperand(output, quad->result);
        fputs(")\n", output);
    }
    // 【逐句】所有指令写完后才附上 sN 和 vN 的表。比如看到 PRINT_STRING s0，可以往文件尾部查询 s0
    // 【逐句】对应的字节。
    writeIrData(output, program);
    // 【逐句】这一层检查 FILE 的错误标志。调用者关闭输出流时，还会检查最后一批缓冲数据是否写成功。
    return ferror(output) == 0;
}
~~~

**例子**

对 `x=8` 的综合样例，文件先出现 `(PRINT_STRING, s0, -, -)` 等指令，后面再列 `s0` 的字节。

<a id="fn-freeIrProgram"></a>
#### 12. freeIrProgram

`词法分析/ir.c:283`

释放 `program` 管理的资源，函数返回 `void`。

~~~c
void freeIrProgram(IrProgram *program)
{
    for (size_t i = 0; i < program->stringCount; i++)
    {
        // 【逐句】先释放每项单独申请的字节。此时外层 strings 数组还有效，所以仍能访问每个 bytes
        // 【逐句】指针。
        free(program->strings[i].bytes);
    }
    for (size_t i = 0; i < program->objectCount; i++)
    {
        // 【逐句】逐项释放对象的初值数组。无需保存初值的项可为空，free(NULL) 可安全调用。
        free(program->objects[i].initial);
    }
    // 【逐句】内层数据都释放后，才释放对象表、字符串表和指令表这三块外层内存。
    free(program->objects);
    free(program->strings);
    free(program->data);
    // 【逐句】把刚释放的指针和计数统一清零，调用者看到的是一个空容器。
    initIrProgram(program);
}
~~~

**例子**

`printf("x=%d\n", x)` 登记的 `x=` 与换行各有一块独立副本，等 IR 调试文件和 MIPS 都写完后，两块副本才由这里释放。

<a id="ir-gen-c"></a>
## 3. ir_gen.c：从语法树到四元式

本节按 `ir_gen.c` 中的定义顺序排列。点击函数名可以直接跳到源码和例子。

- **节点、符号与操作数辅助函数**　[isNode](#fn-isNode) · [findChild](#fn-findChild) · [immediate](#fn-immediate) · [immediateValue](#fn-immediateValue) · [failValue](#fn-failValue) · [emit](#fn-emit) · [getSymbol](#fn-getSymbol) · [getObject](#fn-getObject) · [isArray](#fn-isArray) · [elementType](#fn-elementType) · [byteWidth](#fn-byteWidth)
- **栈槽与控制流标签**　[reserveFrame](#fn-reserveFrame) · [newTemporary](#fn-newTemporary) · [newLabel](#fn-newLabel) · [mark](#fn-mark) · [jump](#fn-jump)
- **字符串、字面量与运算**　[decodeEscape](#fn-decodeEscape) · [decodeString](#fn-decodeString) · [generateNumber](#fn-generateNumber) · [binaryOpcode](#fn-binaryOpcode) · [generateOperation](#fn-generateOperation)
- **左值与数组寻址**　[arrayBase](#fn-arrayBase) · [indexAddress](#fn-indexAddress) · [generateAddress](#fn-generateAddress) · [generateLVal](#fn-generateLVal)
- **表达式、实参与调用**　[generateArguments](#fn-generateArguments) · [generateBuiltin](#fn-generateBuiltin) · [generateCall](#fn-generateCall) · [generateExpression](#fn-generateExpression)
- **声明、语句块与打印**　[generateDefinition](#fn-generateDefinition) · [generateDeclaration](#fn-generateDeclaration) · [generateBlock](#fn-generateBlock) · [emitText](#fn-emitText) · [generatePrintf](#fn-generatePrintf)
- **控制流与函数整体**　[generateCondition](#fn-generateCondition) · [generateIf](#fn-generateIf) · [generateWhile](#fn-generateWhile) · [generateSwitch](#fn-generateSwitch) · [generateStatement](#fn-generateStatement) · [generateFunction](#fn-generateFunction) · [generateIr](#fn-generateIr)

### 3.1 节点、符号与操作数辅助函数

<a id="fn-isNode"></a>
#### 01. isNode

`词法分析/ir_gen.c:34`

比较 `node` 的类别名与 `name`。`node` 允许为空，匹配返回非零。

~~~c
static int isNode(const SyntaxNode *node, const char *name)
{
    // 【逐句】先用 && 保护空指针：node 为 NULL 时直接得到 0。对数字终结符，node->name 是 INTCON，
    // 【逐句】所以 name="INTCON" 时 strcmp 得到 0，整个判断为真。
    return node != NULL && strcmp(node->name, name) == 0;
}
~~~

**例子**

`isNode(数字节点, "INTCON")` 对源码 `123` 的终结符成立，原始文本另在 `node->token->value` 中。

<a id="fn-findChild"></a>
#### 02. findChild

`词法分析/ir_gen.c:43`

在有效 `node` 的直接孩子里查第一个名为 `name` 的节点。返回该节点或 `NULL`。

~~~c
static const SyntaxNode *findChild(const SyntaxNode *node, const char *name)
{
    // 【逐句】只循环当前节点的 children 数组。查 a[i+1] 时，里面整个 i+1 表达式是 LVal
    // 【逐句】的一个直接孩子。
    for (size_t i = 0; i < node->childCount; i++)
    {
        if (isNode(node->children[i], name))
        {
            // 【逐句】第一次匹配就把这个现有节点的地址交给调用者。`a` 没有 Exp 孩子，循环结束会返回
            // 【逐句】NULL。
            return node->children[i];
        }
    }
    return NULL;
}
~~~

**例子**

`a[i+1]` 的 `LVal` 直接包含下标 `Exp`，`findChild(lval, "Exp")` 返回整棵 `i+1` 子树。直接引用 `a` 时返回 `NULL`。

<a id="fn-immediate"></a>
#### 03. immediate

`词法分析/ir_gen.c:58`

把整型 `value` 包成 `IR_IMMEDIATE` 类型的 `IrOperand`。

~~~c
static IrOperand immediate(int value)
{
    // 【逐句】immediate(4) 把第一个字段设为 IR_IMMEDIATE，第二个字段设为 4。它放进 LOAD.arg2
    // 【逐句】时表示宽度，放进 MUL.arg2 时表示乘数。
    return (IrOperand){IR_IMMEDIATE, value};
}
~~~

**例子**

`immediate(4)` 在 `(LOAD, v11, 4, t64)` 里表示访问宽度，在 `(MUL, 3, 4, t12)` 里表示右操作数。字段语义由操作码决定。

<a id="fn-immediateValue"></a>
#### 04. immediateValue

`词法分析/ir_gen.c:66`

把数值 `value` 和源语言类型 `type` 组合成 `Value`。

~~~c
static Value immediateValue(DataType type, int value)
{
    // 【逐句】以字符 A 为例，immediate(65) 构造操作数，第二个字段保留 TYPE_CHAR。
    // 【逐句】表达式调用者可以同时读 operand.value=65 和 type=TYPE_CHAR。
    return (Value){immediate(value), type};
}
~~~

**例子**

`immediateValue(TYPE_CHAR, 65)` 的操作数是整数位模式 `65`，类型信息表明它来自字符 `'A'`。

<a id="fn-failValue"></a>
#### 05. failValue

`词法分析/ir_gen.c:75`

在 `gen` 中记录翻译失败，并构造一个 `TYPE_ERROR` 的返回值。

~~~c
static Value failValue(Generator *gen)
{
    // 【逐句】设置共享的失败位，让外层和 emit 看见失败。例如编译期除零失败后，
    // 【逐句】后续不能继续当正常表达式生成代码。
    gen->failed = 1;
    // 【逐句】返回一个显式的失败值：操作数为空，类型标成错误。
    return (Value){none, TYPE_ERROR};
}
~~~

**例子**

编译期求值 `4 / 0` 时，`evaluateIrOperation` 返回 `0`，`generateOperation` 会调用这里向上传播失败。

<a id="fn-emit"></a>
#### 06. emit

`词法分析/ir_gen.c:85`

用 `op`、`a`、`b`、`result` 构造四元式，追加到 `gen->program`。

~~~c
static void emit(Generator *gen, IrOpcode op, IrOperand a, IrOperand b, IrOperand result)
{
    // 【逐句】把传入的 op、a、b、result 按 IrQuad 成员顺序打包。failed 已置位时 && 短路；否则追加，
    // 【逐句】追加返回 0 才进入分支置失败位。
    if (!gen->failed && !emitIr(gen->program, (IrQuad){op, a, b, result}))
    {
        gen->failed = 1;
    }
}
~~~

**例子**

`emit(gen, IR_LOAD, v8, immediate(4), t20)` 追加 `(LOAD, v8, 4, t20)`。其中 `v8`、`t20` 是对操作数的简写。

<a id="fn-getSymbol"></a>
#### 07. getSymbol

`词法分析/ir_gen.c:97`

按标识符节点 `identifier` 上的语义绑定，从 `gen->symbols` 返回 `Symbol` 指针。

~~~c
static const Symbol *getSymbol(const Generator *gen, const SyntaxNode *identifier)
{
    // 【逐句】如果 a 的 symbolId=10，这行取 symbols[9] 的地址，可以从中读到 TYPE_INT_ARRAY。
    // 【逐句】减一是因为绑定编号从 1 起，而 C 数组下标从 0 起。
    return &gen->symbols->symbols[identifier->symbolId - 1];
}
~~~

**例子**

综合样例的 `a` 的 `symbolId` 是 `10`。`getSymbol` 读 `symbols[9]`，得到 `TYPE_INT_ARRAY`。

<a id="fn-getObject"></a>
#### 08. getObject

`词法分析/ir_gen.c:106`

把标识符的 `symbolId` 包装成 `IR_OBJECT`，返回对象引用。

~~~c
static IrOperand getObject(const SyntaxNode *identifier)
{
    // 【逐句】x 的编号若为 11，得到 {IR_OBJECT,11}，打印为 v11。以后按 objects[11] 查偏移，
    // 【逐句】实际偏移可能是 28。
    return (IrOperand){IR_OBJECT, (int)identifier->symbolId};
}
~~~

**例子**

综合样例的 `x` 得到 `{IR_OBJECT, 11}`，即 `v11`。查 `objects[11]` 才知道它位于 `$fp+28`。

<a id="fn-isArray"></a>
#### 09. isArray

`词法分析/ir_gen.c:114`

判断 `type` 是 `TYPE_INT_ARRAY` 或 `TYPE_CHAR_ARRAY`。

~~~c
static int isArray(DataType type)
{
    // 【逐句】char a[2] 的整体类型通过右侧判断。a[1] 的类型只是一项 TYPE_CHAR，因此两个比较均为假。
    return type == TYPE_INT_ARRAY || type == TYPE_CHAR_ARRAY;
}
~~~

**例子**

`char a[2]` 的 `a` 整体通过检查。`a[1]` 在取出元素类型后属于 `TYPE_CHAR`。

<a id="fn-elementType"></a>
#### 10. elementType

`词法分析/ir_gen.c:122`

给已知数组类型 `type` 取元素类型。

~~~c
static DataType elementType(DataType type)
{
    // 【逐句】调用方已确认正在访问数组的一项。int a[2] 给出 TYPE_INT_ARRAY，表达式 a[1] 需要
    // 【逐句】TYPE_INT，所以取问号左支。
    return type == TYPE_INT_ARRAY ? TYPE_INT : TYPE_CHAR;
}
~~~

**例子**

`getSymbol` 给出 `int a[2]` 的数组类型；翻译 `a[1]` 时用 `elementType` 得到元素类型 `TYPE_INT`。

<a id="fn-byteWidth"></a>
#### 11. byteWidth

`词法分析/ir_gen.c:131`

返回 `type` 对应值或数组元素的字节数。

~~~c
static int byteWidth(DataType type)
{
    // 【逐句】TYPE_CHAR_ARRAY 在这里返回元素宽度 1。用宽度计算 p[1] 的偏移时加 1 字节，
    // 【逐句】形参槽里保存的四字节地址由另一条 LOAD 读取。
    return type == TYPE_CHAR || type == TYPE_CHAR_ARRAY ? 1 : 4;
}
~~~

**例子**

`char p[]` 的基址槽要用 `LOAD` 读 4 字节，访问 `p[1]` 时计算元素偏移却只使用 `byteWidth(TYPE_CHAR_ARRAY) == 1`。

### 3.2 栈槽与控制流标签

<a id="fn-reserveFrame"></a>
#### 12. reserveFrame

`词法分析/ir_gen.c:141`

为当前函数预留 `length` 个元素，每个 `width` 字节。返回相对 `$fp` 的起点，并更新 `gen->frameBytes`。

~~~c
static int reserveFrame(Generator *gen, int length, int width)
{
    // 【逐句】例如先放完 char c 后 frameBytes=9，准备放 int a[2] 时 width=4。先算 (9+3)/4=3，再乘
    // 【逐句】4，得到向上对齐的起点 12。
    int64_t base = ((int64_t)gen->frameBytes + width - 1) / width * width;
    // 【逐句】length=2，数组占 2×4=8 字节，区间为 12～19，下一可用位置 end=20。
    int64_t end = base + (int64_t)length * width;
    // 【逐句】完整帧最后还要加 7 再做八字节对齐。这里预留这个范围，用 int64_t 做中间计算，
    // 【逐句】以便检查后再转 int。
    if (end > INT_MAX - 7)
    {
        gen->failed = 1;
        return 0;
    }

    // 【逐句】把分配游标更新为 20。下一次调用从新游标继续。
    gen->frameBytes = (int)end;
    // 【逐句】返回起点 12，调用者存到对象表的 offset。返回值与刚写入 frameBytes 的 20 用途不同。
    return (int)base;
}
~~~

**手推一次。** 假设函数当前 `frameBytes=9`，调用 `reserveFrame(gen,2,4)` 给 `int a[2]` 分配空间。

| 走到哪一句 | 当前这一步的实际计算 |
| --- | --- |
| `base = (9+4-1)/4*4` | `base=12`，偏移 `9～11` 留作对齐空隙。 |
| `end = base + 2*4` | `end=20`，数组实际占偏移 `12～19`。 |
| `gen->frameBytes=(int)end` | 下一项分配从 `20` 起。 |
| `return (int)base` | 调用者把 `12` 写到 `a` 的 `IrObject.offset`。 |

<a id="fn-newTemporary"></a>
#### 13. newTemporary

`词法分析/ir_gen.c:159`

为一个运行时中间值分配四字节临时槽，返回 `IR_TEMP`。

~~~c
static IrOperand newTemporary(Generator *gen)
{
    // 【逐句】假设游标为 12。reserveFrame 返回 12 并把游标推进到 16，再把 12 包成临时槽 t12，
    // 【逐句】运行时用 12($fp) 访问。
    return (IrOperand){IR_TEMP, reserveFrame(gen, 1, 4)};
}
~~~

**例子**

实测 `(MUL, 3, 4, t12)` 的 `t12` 来自这类分配，运行时值 `12` 被保存到 `12($fp)`。临时槽也可以保存地址。

<a id="fn-newLabel"></a>
#### 14. newLabel

`词法分析/ir_gen.c:168`

从 `gen` 分配一个全程序唯一的标签编号，返回 `IR_LABEL`。

~~~c
static IrOperand newLabel(Generator *gen)
{
    // 【逐句】后面会执行自增。编号到上限时先置 failed 并返回 none，避免计数器溢出。
    if (gen->nextLabel == INT_MAX)
    {
        gen->failed = 1;
        return none;
    }
    // 【逐句】若原来是 2，先用 2 构造 L2，再把计数加为 3。这里没有调用 emit，定义位置由 mark 决定。
    return (IrOperand){IR_LABEL, gen->nextLabel++};
}
~~~

**例子**

从 `nextLabel=0` 开始连调三次，分别拿到 `L0`、`L1`、`L2`。此时已有编号，插入定义的位置由 `mark` 决定。

<a id="fn-mark"></a>
#### 15. mark

`词法分析/ir_gen.c:181`

在当前四元式位置定义已分配的 `target`。

~~~c
static void mark(Generator *gen, IrOperand target)
{
    // 【逐句】传入 L0 时在当前位置追加 (LABEL, -, -, L0)。后面的循环条件若紧接着生成，跳回 L0
    // 【逐句】就会重新算条件。
    emit(gen, IR_MARK, none, none, target);
}
~~~

**例子**

在条件计算之前 `mark(gen, head)`，以后的循环回跳会先重新读取循环变量，再比较。

<a id="fn-jump"></a>
#### 16. jump

`词法分析/ir_gen.c:189`

向 IR 追加无条件跳往标签 `target` 的指令。

~~~c
static void jump(Generator *gen, IrOperand target)
{
    // 【逐句】例如 target=L0，追加 (JUMP, -, -, L0)。目的地在 result 字段，后端用它写出 j L0。
    emit(gen, IR_JUMP, none, none, target);
}
~~~

**例子**

循环末尾 `jump(gen, head)` 若 `head=L0`，则产生 `(JUMP, -, -, L0)`，后端生成 `j L0` 和 `nop`。

### 3.3 字符串、字面量与运算

<a id="fn-decodeEscape"></a>
#### 17. decodeEscape

`词法分析/ir_gen.c:198`

把反斜杠之后的单个字节 `code` 转成转义后的字符值。

~~~c
static unsigned char decodeEscape(unsigned char code)
{
    switch (code)
    {
        // 【逐句】收到的是原文本反斜杠后面的 n，返回一个换行字节 10。
        case 'n': return '\n';
        case 't': return '\t';
        case 'r': return '\r';
        // 【逐句】走这一支时 0 是原文的数字字符，返回的是数值为 0 的终止字节。
        case '0': return '\0';
        // 【逐句】例如传入第二个反斜杠时，直接保留一个反斜杠。
        default: return code;
    }
}
~~~

**例子**

`decodeEscape('n')` 返回 `10`。字符 `'0'` 本身的编码是 `48`，字符常量 `'\0'` 走转义分支后得到 `0`。

<a id="fn-decodeString"></a>
#### 18. decodeString

`词法分析/ir_gen.c:215`

把带引号的 token 文本 `literal` 解码为 `IrString`，由调用者释放返回的字节缓冲区。`gen` 用于记录分配失败。

~~~c
static IrString decodeString(Generator *gen, const char *literal)
{
    // 【逐句】以带双引号的 x=%d\n 为例，原 token 包括引号以及反斜杠、n 两个字符，长度为 8。
    size_t rawLength = strlen(literal);
    // 【逐句】申请 8 字节即可容纳解码内容。分配失败时设置 gen->failed 并返回空记录。
    unsigned char *bytes = malloc(rawLength);
    if (bytes == NULL)
    {
        gen->failed = 1;
        return (IrString){0};
    }

    size_t length = 0;
    // 【逐句】从 1 开始跳过左引号，i+1 < rawLength 让 i 停在右引号前。i 是输入位置，length
    // 【逐句】是写入位置。
    for (size_t i = 1; i + 1 < rawLength; i++)
    {
        unsigned char ch = (unsigned char)literal[i];
        if (ch == '\\' && i + 2 < rawLength)
        {
            // 【逐句】i=5 时是反斜杠。先 ++i 取下标 6 的 n，解成 10，随后这一轮只写一个字节。
            ch = decodeEscape((unsigned char)literal[++i]);
        }
        bytes[length++] = ch;
    }
    // 【逐句】返回缓冲区和 5 个有效字节：120,61,37,100,10。调用者按 length 读取，之后负责释放
    // 【逐句】bytes。
    return (IrString){bytes, length};
}
~~~

**例子**

解码 `"x=%d\n"` 的 8 个原始字符，得到 `120, 61, 37, 100, 10` 共 5 字节。这里保留 `%d`，由 `generatePrintf` 另行识别。

<a id="fn-generateNumber"></a>
#### 19. generateNumber

`词法分析/ir_gen.c:242`

把 INTCON 或 CHARCON 终结符节点 `token` 翻译成带类型的立即数。

~~~c
static Value generateNumber(const SyntaxNode *token)
{
    // 【逐句】左边的 token 是语法树终结符参数，右边箭头的 token 是节点持有的词法记录。value
    // 【逐句】才是原文本。
    const char *text = token->token->value;
    if (isNode(token, "CHARCON"))
    {
        int value = text[1] == '\\' ? decodeEscape((unsigned char)text[2])
                                    : (unsigned char)text[1];
        // 【逐句】普通字符 A 从 text[1] 取 65。反斜杠分支取 text[2] 解码，例如 n 变为 10。两者都带
        // 【逐句】TYPE_CHAR 返回。
        return immediateValue(TYPE_CHAR, value);
    }

    // 用无符号运算读取 32 位字，负号由其外层 UnaryExp 翻译。
    uint32_t word = 0;
    for (const char *digit = text; *digit != '\0'; digit++)
    {
        // 【逐句】对文本 123，三轮从 0 算出 1、12、123。*digit-'0' 把数字字符变成该位的数值。
        word = word * 10u + (unsigned int)(*digit - '0');
    }
    // 【逐句】最后把 32 位位模式解释为有符号数。较大位模式走问号右支；例如 0xFFFFFFFF 得到 -1。
    int value = word <= INT32_MAX ? (int)word : -1 - (int)(UINT32_MAX - word);
    return immediateValue(TYPE_INT, value);
}
~~~

**例子**

读 `"123"` 时，`word` 依次为 `1`、`12`、`123`，返回 `TYPE_INT`。读 `'A'` 得值 `65` 和 `TYPE_CHAR`。

<a id="fn-binaryOpcode"></a>
#### 20. binaryOpcode

`词法分析/ir_gen.c:266`

把 `operatorNode` 的文法 token 类别映射为 IR 算术或比较操作码。

~~~c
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
        // 【逐句】拿孩子节点的类别名查当前表项。3 * 4 的中间孩子叫 MULT，匹配后返回该项的 IR_MUL。
        if (isNode(operatorNode, operators[i].token))
        {
            return operators[i].op;
        }
    }
    // 【逐句】表项没有匹配时返回约定的标记。generateExpression 检查到这个标记会调用 failValue，
    // 【逐句】而非发出一条 MOVE。
    return IR_MOVE;
}
~~~

**例子**

`3 * 4` 的三个直接孩子是左操作数、`MULT`、右操作数，`node->children[1]` 查到 `IR_MUL`。

<a id="fn-generateOperation"></a>
#### 21. generateOperation

`词法分析/ir_gen.c:293`

根据 `op`、已翻译的 `left/right`、结果 `type` 和 `constant` 决定求值方式，返回结果 `Value`。

~~~c
static Value generateOperation(Generator *gen, IrOpcode op, Value left, Value right,
                               DataType type, int constant)
{
    // 【逐句】上层状态已经失败时，立即返回错误 Value，防止把无效操作数交给求值器或 emit。
    if (gen->failed)
    {
        return (Value){none, TYPE_ERROR};
    }
    if (constant)
    {
        int value;
        // 【逐句】constant=1 时左右输入已经要用立即数表示。以数组长度 3*4 为例，op=IR_MUL，传入 3、
        // 【逐句】4 及 &value，成功后 value=12。
        if (!evaluateIrOperation(op, left.operand.value, right.operand.value, &value))
        {
            return failValue(gen);
        }
        // 【逐句】常量模式直接返回数值。结果类型为 char 时先按位与 255，例如 260 变成 4。
        return immediateValue(type, type == TYPE_CHAR ? value & 255 : value);
    }

    IrOperand result = newTemporary(gen);
    // 【逐句】普通模式下，若 result=t12，就追加 (MUL, 3, 4, t12)。乘积将来由 MIPS 写入槽，
    // 【逐句】生成器现在只返回引用。
    emit(gen, op, left.operand, right.operand, result);
    if (type == TYPE_CHAR && op != IR_TRUNC_CHAR)
    {
        // char 算术逐步按 8 位无符号值回绕。
        // 【逐句】char 运算后追加截断。读写都使用同一个 result 槽，执行后原先的 260 就被 4 替换。
        emit(gen, IR_TRUNC_CHAR, result, none, result);
    }
    return (Value){result, type};
}
~~~

**例子**

普通局部的 `3 * 4` 可产生 `(MUL, 3, 4, t12)`。声明 `int a[3 * 4];` 时，该子表达式在常量模式直接返回 `12`，供布局使用。

### 3.4 左值与数组寻址

<a id="fn-arrayBase"></a>
#### 22. arrayBase

`词法分析/ir_gen.c:324`

求数组 `object` 的基址，返回将保存该地址的临时槽。

~~~c
static IrOperand arrayBase(Generator *gen, IrOperand object)
{
    // 【逐句】先为将来算出的数组地址准备四字节槽。返回的 base 只是这个临时槽的描述。
    IrOperand base = newTemporary(gen);
    // 【逐句】例如 object=v9，就用 9 查对象表。是否为数组形参，取决于这项的 isArrayParameter 字段。
    const IrObject *storage = &gen->program->objects[object.value];

    // 数组形参的槽位中保存四字节指针。数组对象本身使用它的起始地址。
    if (storage->isArrayParameter)
    {
        // 【逐句】数组形参 p 的槽里已保存调用者传来的地址，例如 1008。LOAD 从 p 的槽读取四字节，
        // 【逐句】base 得到 1008。
        emit(gen, IR_LOAD, object, immediate(4), base);
    }
    else
    {
        // 【逐句】普通数组 a 的存储位置就是元素区的起点。ADDR 直接计算 a 的地址，例如 1008，并交给
        // 【逐句】base。
        emit(gen, IR_ADDR, object, none, base);
    }
    return base;
}
~~~

**例子**

实测 `second(a)` 样例中，主函数用 `(ADDR, v10, -, t36)` 取 `a` 的基址。进入 `second` 后，`(LOAD, v9, 4, t12)` 从形参槽 `p` 取回同一个基址。

<a id="fn-indexAddress"></a>
#### 23. indexAddress

`词法分析/ir_gen.c:345`

对 `base` 加上 `index` 对应的元素偏移。`width` 是元素宽度，返回地址临时槽。

~~~c
static IrOperand indexAddress(Generator *gen, IrOperand base, IrOperand index, int width)
{
    // 【逐句】给元素地址准备一个临时槽。这个槽里以后装的是位置，如 1009。
    IrOperand address = newTemporary(gen);
    // 【逐句】base=1008、index=1 时，char 的 INDEX_BYTE 得 1009；int 的 INDEX_WORD 需将下标乘 4，得
    // 【逐句】1012。两条指令的结果都写入 address。
    emit(gen, width == 1 ? IR_INDEX_BYTE : IR_INDEX_WORD, base, index, address);
    return address;
}
~~~

**例子**

假设基址为 `1008`。`char` 数组的第 1 项地址为 `1009`，`int` 数组的第 1 项地址为 `1012`。对应后端是否先把下标左移两位。

<a id="fn-generateAddress"></a>
#### 24. generateAddress

`词法分析/ir_gen.c:356`

根据 `lval` 得到存储位置或存放地址的操作数。

~~~c
static IrOperand generateAddress(Generator *gen, const SyntaxNode *lval)
{
    // 【逐句】LVal 的第一个孩子是标识符。对 a[i]，先找到 a，再通过绑定的 symbolId
    // 【逐句】取得类型与对象引用。
    const SyntaxNode *identifier = lval->children[0];
    const Symbol *symbol = getSymbol(gen, identifier);
    IrOperand object = getObject(identifier);
    if (!isArray(symbol->type))
    {
        // 【逐句】若类型不是数组，例如 x 是 int，返回 v11。后端需要时以对象表求 x 的地址。
        return object;
    }

    IrOperand base = arrayBase(gen, object);
    // 【逐句】a 本身无 Exp，直接交出 base。a[i] 的中括号里有 Exp，下行会翻译它。
    const SyntaxNode *index = findChild(lval, "Exp");
    if (index == NULL)
    {
        return base;
    }
    Value subscript = generateExpression(gen, index, 0);
    // 【逐句】用已经求得的下标操作数和元素宽度算地址。在 char a[2] 的 a[1] 例子中，返回 t28，
    // 【逐句】其中将保存元素地址。
    return indexAddress(gen, base, subscript.operand, byteWidth(symbol->type));
}
~~~

**例子**

实测 `a[1]` 的地址生成部分是 `(ADDR, v10, -, t24)` 和 `(INDEX_BYTE, t24, 1, t28)`。返回 `t28`，供写入或继续读值。

<a id="fn-generateLVal"></a>
#### 25. generateLVal

`词法分析/ir_gen.c:380`

将 `lval` 作为表达式求值。`constant` 为真时在编译期求值，返回含类型的 `Value`。

~~~c
static Value generateLVal(Generator *gen, const SyntaxNode *lval, int constant)
{
    // 【逐句】以 char a[2] 的 a[1] 为例，children[0] 指向名为 a 的 IDENFR，语义阶段给它的 symbolId
    // 【逐句】是 10。
    const SyntaxNode *identifier = lval->children[0];
    // 【逐句】getSymbol 用 symbolId-1 查 symbols[9]。读到 symbol->type=TYPE_CHAR_ARRAY，
    // 【逐句】知道定义是字符数组。
    const Symbol *symbol = getSymbol(gen, identifier);
    // 【逐句】在当前 LVal 的直接孩子里找到下标 1 对应的 Exp，所以 index 非空。单写 a 的时候这里得到
    // 【逐句】NULL。
    const SyntaxNode *index = findChild(lval, "Exp");
    // 【逐句】对 a[1] 取问号右支，把 TYPE_CHAR_ARRAY 拆成 TYPE_CHAR。对 a 则保留数组类型。
    // 【逐句】这个局部变量将决定是否需要读取内存。
    DataType type = index == NULL ? symbol->type : elementType(symbol->type);
    // 【逐句】普通 printf 实参或右值传 constant=0，整个分支跳过。数组长度 int out[sizes[1]] 的
    // 【逐句】sizes[1] 则以 constant=1 翻译。
    if (constant)
    {
        // 【逐句】常量路径用符号编号查存储记录。假设 const int sizes[3]={2,4} 已经登记，记录里有
        // 【逐句】width=4、length=3、initialCount=2 和初值 2、4。
        const IrObject *object = &gen->program->objects[identifier->symbolId];
        // 【逐句】三个条件任一个为真就失败：变量并非 const、对象还没被登记、当前取的是整个数组。
        // 【逐句】sizes[1] 已登记且 type=TYPE_INT，因此通过。
        if (symbol->kind != SYMBOL_CONST || object->width == 0 || isArray(type))
        {
            return failValue(gen);
        }

        // 标量取第 0 项，常量数组下标也必须先在编译期求值。
        // 【逐句】标量取初值表第 0 项。sizes[1] 有下标，递归以 constant=1 求出立即数 1，pos=1。
        int pos = index == NULL ? 0 : generateExpression(gen, index, 1).operand.value;
        // 【逐句】用声明总长度做边界判断。pos=1 小于 length=3，进入取值；pos=3 时直接失败。
        if (gen->failed || pos < 0 || pos >= object->length)
        {
            return failValue(gen);
        }
        // 在声明长度内但未显式初始化的常量数组元素按 0 查询。
        // 【逐句】此处比较的是保存了几个显式初值。pos=1 小于 initialCount=2，读 initial[1]=4；pos=2
        // 【逐句】虽在数组内，但省略了初值，所以为 0。
        int value = (size_t)pos < object->initialCount ? object->initial[pos] : 0;
        // 【逐句】编译期分支结束。sizes[1] 返回 {立即数4, TYPE_INT}，调用者直接拿 4 做数组长度。
        return immediateValue(type, value);
    }

    // 【逐句】回到普通运行时分支。实测 char a[2] 的 a[1] 生成地址槽 t28，假设运行时它装入 1009。
    // 【逐句】此时还没有读出 B。
    IrOperand address = generateAddress(gen, lval);
    if (isArray(type))
    {
        // 【逐句】只有整个数组走这里。例如 second(a) 的参数 a 得到基址槽 t36 和 TYPE_CHAR_ARRAY，
        // 【逐句】供后面的 ARG 使用。
        return (Value){address, type};
    }
    // 此时有了地址，再读取内存，将取出的值放进独立临时槽。
    // 【逐句】标量或一项元素进入这里。实测 a[1] 分到 t32，用来保存刚才还没取出的字符。
    IrOperand result = newTemporary(gen);
    // 【逐句】代入 address=t28、type=TYPE_CHAR、result=t32，发出 (LOAD, t28, 1, t32)。运行时从地址
    // 【逐句】1009 读一个字节 B。
    emit(gen, IR_LOAD, address, immediate(byteWidth(type)), result);
    // 【逐句】普通取值最后返回 {t32, TYPE_CHAR}。打印函数用的是 t32 中的字符，t28
    // 【逐句】仍用于记录元素位置。
    return (Value){result, type};
}
~~~

**手推三条路径。** 第一和第二条来自实测的 `char a[2]={'A','B'}; printf("%c %c\n",a[1],second(a));`。

**A. 运行时读 `a[1]`，传入 `constant=0`。**

| 走到哪一句 | 这次具体得到了什么 |
| --- | --- |
| `identifier = lval->children[0]` | 找到 `a` 的标识符节点，`symbolId=10`。 |
| `symbol = getSymbol(gen,identifier)` | 从符号表查到 `TYPE_CHAR_ARRAY`。 |
| `index = findChild(lval,"Exp")` | 找到中括号内的 `1`，所以 `index != NULL`。 |
| `type = index == NULL ? symbol->type : elementType(symbol->type)` | `type=TYPE_CHAR`，当前表达式表示一个元素。 |
| `address = generateAddress(gen,lval)` | 生成 `(ADDR, v10, -, t24)` 和 `(INDEX_BYTE, t24, 1, t28)`，返回 `t28`。假设数组基址为 1008，MIPS 执行后 `t28=1009`。 |
| `if (isArray(type))` | `TYPE_CHAR` 是元素类型，条件为假，继续读内存。 |
| `result = newTemporary(gen)` → `emit(gen, IR_LOAD, address, immediate(byteWidth(type)), result)` | 分配 `t32`，再发出 `(LOAD, t28, 1, t32)`。MIPS 从地址 1009 读一个字节，`t32=66`，就是字符 `B`。 |
| `return (Value){result,type}` | 交给打印方的是 `{t32,TYPE_CHAR}`。 |

**B. 传 `second(a)`，同样传 `constant=0`。** `index=NULL`，所以 `type=TYPE_CHAR_ARRAY`。`generateAddress` 发 `(ADDR, v10, -, t36)` 并返回 `t36`。接着 `isArray(type)` 为真，直接返回 `{t36,TYPE_CHAR_ARRAY}`，随后 `ARG` 压入的是数组起点 1008。

**C. 编译期查 `sizes[1]`，传入 `constant=1`。** 实测声明为 `const int sizes[3]={2,4}; int a[sizes[1]];`。对象的 `width=4`、`length=3`、`initialCount=2`，`initial=[2,4]`。`generateExpression(gen,index,1)` 得到 `pos=1`，由于 `0 ≤ 1 < 3` 通过边界检查。接着 `1 < initialCount` 为真，从 `initial[1]` 读出 4，返回 `{立即数4,TYPE_INT}`。查询 `sizes[2]` 时仍在声明长度内，但 `2 < 2` 为假，因此求值结果为 0。

### 3.5 表达式、实参与调用

<a id="fn-generateArguments"></a>
#### 26. generateArguments

`词法分析/ir_gen.c:421`

翻译 `node` 的实参表达式。`first` 是第一个实参在直接孩子中的下标，`count` 是参数个数。返回调用者负责释放的 `Value` 数组。

~~~c
static Value *generateArguments(Generator *gen, const SyntaxNode *node,
                                size_t first, size_t count)
{
    // 【逐句】零参数时直接返回 NULL，failed 保持原状态。上层据此可以支持 FuncRParams 不存在的调用。
    if (count == 0)
    {
        return NULL;
    }
    if (count > SIZE_MAX / sizeof(Value))
    {
        gen->failed = 1;
        return NULL;
    }

    // 【逐句】申请的是译完后的 Value 数组。例如两个参数要为两个 {operand,type} 预留空间。
    Value *args = malloc(count * sizeof(Value));
    if (args == NULL)
    {
        gen->failed = 1;
        return NULL;
    }
    for (size_t i = 0; i < count && !gen->failed; i++)
    {
        // Exp 与逗号交替，相邻两个实参的直接孩子下标相差 2。
        // 【逐句】按 i=0、1 递增。若是 printf 的实参，第一个 Exp 在 4，第二个在 6，中间的 5 是逗号。
        // 【逐句】每次把生成后的值保存到对应 args 项。
        args[i] = generateExpression(gen, node->children[first + 2 * i], 0);
    }
    if (gen->failed)
    {
        // 【逐句】递归翻译某个实参失败时，在这里释放已分配的数组。正常返回指针后则由调用者释放。
        free(args);
        return NULL;
    }
    return args;
}
~~~

**手推实测样例。** `printf("%c %c\n",a[1],second(a));` 传入 `node=Stmt`、`first=4`、`count=2`。函数先分配两个 `Value`。

| 循环下标 i | `first + 2*i` | 存入 `args[i]` 的译出结果 |
| --- | ---: | --- |
| 0 | 4 | `a[1]` 经 `ADDR → INDEX_BYTE → LOAD` 读到 `t32`，保存 `{t32,TYPE_CHAR}`。 |
| 1 | 6 | `second(a)` 的实参基址先装入 `t36`，发 `CALL f8` 后返回字符临时槽 `t40`，保存 `{t40,TYPE_CHAR}`。 |

`generateArguments` 返回这两个项的地址。随后 `generatePrintf` 扫到两个 `%c`，依次使用 `args[0]` 和 `args[1]`。

<a id="fn-generateBuiltin"></a>
#### 27. generateBuiltin

`词法分析/ir_gen.c:457`

将内建函数的语义符号 `symbol` 和已求好的实参 `args` 译成读写 IR，返回调用表达式的 `Value`。

~~~c
static Value generateBuiltin(Generator *gen, const Symbol *symbol, const Value *args)
{
    // 【逐句】symbol 来自语义阶段对内建函数名的绑定。先取名字，args 中已经有按顺序求好的实参。
    const char *name = symbol->name;
    if (strcmp(name, "get_int") == 0 || strcmp(name, "get_char") == 0)
    {
        IrOperand result = newTemporary(gen);
        // 【逐句】get_int 返回 int，生成 READ_INT；get_char 返回 char，生成 READ_CHAR。两种情况下
        // 【逐句】result 是运行后存放读入值的槽。
        emit(gen, symbol->type == TYPE_INT ? IR_READ_INT : IR_READ_CHAR, none, none, result);
        return (Value){result, symbol->type};
    }

    if (strcmp(name, "get_string") == 0)
    {
        // 【逐句】get_string(buf,8) 的 args[0] 携带缓冲区基址，args[1] 携带数值 8，输出字符会写回
        // 【逐句】buf。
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
        // 【逐句】put_int(42) 走 PRINT_INT 分支，arg1 是整数 42；字符、
        // 【逐句】字符串输出沿用相同的发指令格式。
        emit(gen, op, args[0].operand, none, none);
    }
    return (Value){none, TYPE_VOID};
}
~~~

**例子**

实测 `int x = get_int();` 先发 `(READ_INT, -, -, t12)`，再把临时槽中的值存进 `x`。输入 `41` 的样例打印 `42`。

<a id="fn-generateCall"></a>
#### 28. generateCall

`词法分析/ir_gen.c:492`

翻译调用表达式 `node`，返回函数结果或 `void`。

~~~c
static Value generateCall(Generator *gen, const SyntaxNode *node)
{
    const SyntaxNode *identifier = node->children[0];
    const Symbol *symbol = getSymbol(gen, identifier);
    // 【逐句】语义已核对参数数目与类型。这里使用签名记录中的参数数来读取 FuncRParams。
    size_t count = symbol->paramCount;
    if (count > (size_t)INT_MAX / 4)
    {
        return failValue(gen);
    }
    // 先完整翻译各实参中的调用，随后才为本次调用发出 ARG。
    // 【逐句】普通调用的第一个 Exp 位于 FuncRParams 下标 0。f(g(),h()) 的实参先按顺序完成翻译，
    // 【逐句】此时本次 f 的 ARG 尚未发出。
    Value *args = generateArguments(gen, findChild(node, "FuncRParams"), 0, count);
    if (gen->failed)
    {
        return (Value){none, TYPE_ERROR};
    }

    Value result;
    if (symbol->isBuiltin)
    {
        // 【逐句】get_int 这样的库函数生成 READ_INT 等指令。普通用户函数走另一支发 ARG 和 CALL。
        result = generateBuiltin(gen, symbol, args);
    }
    else
    {
        // 逆序压栈后，第一个参数位于被调用函数入口处的 $sp。
        for (size_t i = count; i > 0; i--)
        {
            // 【逐句】若有两个实参，i 从 2 减到 1，依次发 args[1]、args[0]。栈向下增长，实际第 0
            // 【逐句】项会落在最后更新的 $sp 处。
            emit(gen, IR_ARG, args[i - 1].operand, none, none);
        }
        IrOperand target = {IR_FUNCTION, (int)identifier->symbolId};
        // 【逐句】void 调用的 result 为空。有返回值的调用分配一个槽，twice(a[1]) 的实测结果槽是
        // 【逐句】t44。
        IrOperand destination = symbol->type == TYPE_VOID ? none : newTemporary(gen);
        // CALL 保存实参数量，后端据此在返回后回收本次调用的参数区。
        // 【逐句】twice 的编号是 f8。一个实参时发 (CALL, f8, 1, t44)，后端以后按 1×4 回收参数区。
        emit(gen, IR_CALL, target, immediate((int)count), destination);
        result = (Value){destination, symbol->type};
    }
    // 【逐句】四元式已经按值复制各操作数，临时的实参数组可以释放。
    free(args);
    return result;
}
~~~

**手推 `twice(a[1])`。** `getSymbol` 返回 `twice` 的签名，`paramCount=1`，类型为 `TYPE_INT`。`generateArguments` 完成 `a[1]` 的基址、下标和读取，交回 `args[0].operand=t40`。由于 `isBuiltin=0`，循环只执行 `i=1` 一次，发 `(ARG, t40, -, -)`。`target={IR_FUNCTION,8}`、`destination=t44`，于是下一条是 `(CALL, f8, 1, t44)`。最后返回 `{t44,TYPE_INT}`；运行时被调函数才会把 8 送回这个槽。

<a id="fn-generateExpression"></a>
#### 29. generateExpression

`词法分析/ir_gen.c:535`

递归翻译 `node`，返回 `Value`。`constant` 指示是否要求编译期求值，并随递归传入子表达式。

~~~c
static Value generateExpression(Generator *gen, const SyntaxNode *node, int constant)
{
    if (gen->failed || node == NULL)
    {
        return failValue(gen);
    }
    // 【逐句】遇到终结符 3、4 或 'A' 时立刻交给 generateNumber，得到带类型的立即数。
    if (isNode(node, "INTCON") || isNode(node, "CHARCON"))
    {
        return generateNumber(node);
    }
    if (isNode(node, "LVal"))
    {
        // 【逐句】遇到 LVal 时将上下文的 constant 原样传下去。a[1]
        // 【逐句】由这个分支处理读元素或编译期查初值。
        return generateLVal(gen, node, constant);
    }
    // 单孩子的文法包装层直接转给孩子，无需为该层单独发 IR。
    if (node->childCount == 1)
    {
        // 【逐句】像 Exp 包住只有一个孩子的 AddExp 时，直接向下一层走。包装节点本身不产生运算。
        return generateExpression(gen, node->children[0], constant);
    }

    if (isNode(node, "UnaryExp"))
    {
        const SyntaxNode *first = node->children[0];
        if (isNode(first, "IDENFR"))
        {
            // 【逐句】UnaryExp 的第一个孩子是标识符时，当前形状表示一次调用。普通模式例如
            // 【逐句】twice(a[1]) 走 generateCall，常量模式则记录失败。
            return constant ? failValue(gen) : generateCall(gen, node);
        }
        if (isNode(first, "LPARENT"))
        {
            // 显式转换的四个孩子为左括号、BType、右括号和操作数。
            // 【逐句】对于 (char)300，孩子依次是左括号、BType、右括号、操作数，所以下标 3 才是 300。
            // 【逐句】char 转换随后生成 TRUNC_CHAR。
            Value value = generateExpression(gen, node->children[3], constant);
            if (isNode(node->children[1]->children[0], "CHARTK"))
            {
                return generateOperation(gen, IR_TRUNC_CHAR, value,
                                         (Value){none, TYPE_VOID}, TYPE_CHAR, constant);
            }
            // 所有 char 值已做零扩展，转为 int 只需改变类型。
            // 【逐句】此处是显式转 int。若原值为 char，它的低 8 位已被零扩展到了 Value 中，
            // 【逐句】因此保留原操作数，改类型为 TYPE_INT。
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
            // 【逐句】一元负号走这行，例 -3 对应 0-3。若是单目加号，前一个分支会直接返回原值。
            // 【逐句】接下来的 IR_EQ 则实现 !x 与零比较。
            return generateOperation(gen, IR_SUB, zero, value, value.type, constant);
        }
        // 逻辑非 !x 等价于和 0 比较是否相等，结果类型为 int。
        return generateOperation(gen, IR_EQ, value, zero, TYPE_INT, constant);
    }

    if (isNode(node, "PrimaryExp"))
    {
        // 括号表达式的中间孩子是括号内的 Exp。
        // 【逐句】形如 (2+3) 的 PrimaryExp，左右括号占下标 0 和 2，下标 1 是内部 Exp。
        return generateExpression(gen, node->children[1], constant);
    }
    if (node->childCount == 3)
    {
        // 【逐句】对二元表达式，中间孩子是操作符。2+3*4 最外层查到 PLUS，右子树的根查到 MULT。
        IrOpcode op = binaryOpcode(node->children[1]);
        if (op == IR_MOVE)
        {
            return failValue(gen);
        }
        // 先翻译左子树，再翻译右子树。树本身已确定优先级和结合性。
        Value left = generateExpression(gen, node->children[0], constant);
        // 【逐句】右子树 3*4 会先产出运行时的 t12。之后外层才能生成 ADD 2,t12，优先级由语法树决定。
        Value right = generateExpression(gen, node->children[2], constant);
        // 【逐句】比较结果统一为 int 的 0 或 1，算术结果沿用左操作数的类型。
        // 【逐句】合法的两侧类型已由语义阶段核对。
        DataType type = op >= IR_EQ && op <= IR_GE ? TYPE_INT : left.type;
        return generateOperation(gen, op, left, right, type, constant);
    }
    return failValue(gen);
}
~~~

**例子**

实测 `2 + 3 * 4` 的左子树给出 `2`，右子树先生成 `(MUL, 3, 4, t12)`。最后父节点生成 `(ADD, 2, t12, t16)`。运算顺序来自语法树结构。

### 3.6 声明、语句块与打印

<a id="fn-generateDefinition"></a>
#### 30. generateDefinition

`词法分析/ir_gen.c:618`

建立 `definition` 对应的对象布局与初值。`definition` 可以是变量或常量定义。

~~~c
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
        // 【逐句】int a[sizes[1]] 的数组长度要在编译时确定，constant=1，因此返回的操作数直接携带值
        // 【逐句】4。
        length = generateExpression(gen, findChild(definition, "ConstExp"), 1).operand.value;
    }
    // 【逐句】后面会计算 length×width。这行检查失败、负长度和乘法范围，再进入布局分配。
    if (gen->failed || length < 0 || length > INT_MAX / width)
    {
        gen->failed = 1;
        return;
    }

    // isGlobal 表示后端放入数据段。局部 static 也使用静态存储。
    // 【逐句】isGlobal 是存储布局标记。全局声明或局部 static 都放数据段，普通局部走帧内布局。
    object->isGlobal = symbol->scopeId == 1 || symbol->kind == SYMBOL_STATIC_VAR;
    object->width = width;
    object->length = length;
    if (!object->isGlobal)
    {
        // 【逐句】假设局部 int a[2] 从帧内偏移 8 开始，这里保存 offset=8，并前移帧的分配游标。
        object->offset = reserveFrame(gen, length, width);
    }

    const SyntaxNode *initializer = findChild(definition,
        symbol->kind == SYMBOL_CONST ? "ConstInitVal" : "InitVal");
    // 【逐句】例如 int a[2]; 走到这里已经有对象空间，没有显式初值，所以返回，后面的 STORE
    // 【逐句】只为提供了初值的情况生成。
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
        // 【逐句】把字符串解码后的字节数与数组容量取最小值。容量不足时只保留装得下的内容。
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
    // 【逐句】全局、static 与 const 的初值需要编译时可求。普通局部 int x=twice(4)
    // 【逐句】的翻译会保留运行时调用。
    int constant = object->isGlobal || symbol->kind == SYMBOL_CONST;
    if (count > (size_t)length || count > SIZE_MAX / sizeof(int))
    {
        gen->failed = 1;
    }
    if (!gen->failed && constant && count > 0)
    {
        // 【逐句】为显式初值分配每项一个 int 的记录。例如 sizes[3]={2,4} 保存两项，
        // 【逐句】其余隐式零在读取或输出时处理。
        object->initial = malloc(count * sizeof(int));
        if (object->initial == NULL)
        {
            gen->failed = 1;
        }
    }

    // 部分初始化的局部数组需要补零。无初值的局部对象保留未定义初值。
    if (!object->isGlobal && array && count < (size_t)length)
    {
        // 【逐句】局部 int a[3]={2,4} 只给了两项。先清零整个 12 字节，再用后面的 STORE 覆盖两项。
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
            // 【逐句】跳过逗号等孩子后翻译一个有效的 Exp/ConstExp。常量开关使它返回已算数值，
            // 【逐句】或发出计算并返回运行时槽。
            value = generateExpression(gen, child, constant);
        }
        if (constant && !gen->failed)
        {
            // 缓存已求得的初值，供数据段输出或后续常表达式引用。
            // 【逐句】若常量求值成功，写入初值表当前项并递增。后面的常量表达式可从这张表直接查询。
            object->initial[object->initialCount++] = value.operand.value;
        }
        if (!object->isGlobal)
        {
            IrOperand address = array ? indexAddress(gen, base, immediate((int)i), width) : base;
            // 【逐句】局部对象还需要运行时写入。对 char a[2]={'A','B'}，一次 STORE 写入一字节 65 或
            // 【逐句】66。
            emit(gen, IR_STORE, value.operand, immediate(width), address);
        }
    }
    free(text.bytes);
}
~~~

**例子**

实测 `const int sizes[3] = {2, 4}; int a[sizes[1]];`，`sizes` 的初值表含 `2,4`，`a` 的长度算成 `4`。局部 `char a[2]={'A','B'}` 则生成写入 `65`、`66` 的 `STORE`。

<a id="fn-generateDeclaration"></a>
#### 31. generateDeclaration

`词法分析/ir_gen.c:735`

处理一个可能含多个定义的 `Decl` 结点 `declaration`。

~~~c
static void generateDeclaration(Generator *gen, const SyntaxNode *declaration)
{
    // 【逐句】语法树 Decl 先包住一个 ConstDecl 或 VarDecl，这里进入那一层。
    const SyntaxNode *items = declaration->children[0];
    for (size_t i = 0; i < items->childCount && !gen->failed; i++)
    {
        const SyntaxNode *child = items->children[i];
        // 【逐句】只挑真正定义对象的孩子。int a=1,b=2; 的两个 VarDef 都处理，逗号和分号不进入
        // 【逐句】generateDefinition。
        if (isNode(child, "ConstDef") || isNode(child, "VarDef"))
        {
            generateDefinition(gen, child);
        }
    }
}
~~~

**例子**

`int a=1,b=2;` 只进入一次 `generateDeclaration`，分别用两次 `generateDefinition` 安排 `a` 和 `b`。

<a id="fn-generateBlock"></a>
#### 32. generateBlock

`词法分析/ir_gen.c:752`

按源码顺序翻译 `block` 的每个 `BlockItem`。

~~~c
static void generateBlock(Generator *gen, const SyntaxNode *block)
{
    // 【逐句】Block 的第一项和末项是花括号。i 从 1 开始，并在右花括号前停下。
    for (size_t i = 1; i + 1 < block->childCount && !gen->failed; i++)
    {
        // 【逐句】先拿到 BlockItem，再打开它包着的 Decl 或 Stmt。例如 main 的 int a[2] 走声明，
        // 【逐句】后面的 if 走语句。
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
~~~

**例子**

综合样例的 `main` 先处理 `a` 的声明，再处理 `x` 的声明，随后分派 `if` 和 `return`。

<a id="fn-emitText"></a>
#### 33. emitText

`词法分析/ir_gen.c:772`

将 `text` 指向的 `length` 个字节登记后，发出一条字符串打印。

~~~c
static void emitText(Generator *gen, const unsigned char *text, size_t length)
{
    // 【逐句】格式串直接以 %d 开头时，前缀长度为 0。这个分支跳过空片段，所以不会生成空字符串指令。
    if (length == 0 || gen->failed)
    {
        return;
    }
    int id;
    // 【逐句】例如 text 指向 x=、length=2。addIrString 成功时会通过 &id 写回 s0 的编号 0。
    if (!addIrString(gen->program, text, length, &id))
    {
        gen->failed = 1;
        return;
    }

    // 【逐句】把登记好的编号装进 arg1，因此这条四元式是 (PRINT_STRING, s0, -, -)。实际文本留在
    // 【逐句】strings[0]。
    emit(gen, IR_PRINT_STRING, (IrOperand){IR_STRING, id}, none, none);
}
~~~

**例子**

实测 `printf("x=%d\n", x)` 的前缀进入 `emitText(gen, format.bytes, 2)`，生成 `(PRINT_STRING, s0, -, -)`。换行片段之后登记为 `s1`。

<a id="fn-generatePrintf"></a>
#### 34. generatePrintf

`词法分析/ir_gen.c:793`

翻译 `Stmt` 节点 `stmt` 中的格式化输出。先求实参，随后根据格式选择打印操作。

~~~c
static void generatePrintf(Generator *gen, const SyntaxNode *stmt)
{
    // printf ( STRCON [ , Exp ] ... ) ;
    // 【逐句】printf ( STRCON ) ; 固定占 5 项，每多一个参数增加逗号和 Exp 两项。例如有一个 x 时
    // 【逐句】count=1。
    size_t count = (stmt->childCount - 5) / 2;
    // 【逐句】首个实参在 Stmt 的下标 4。这里先把 x 读出到 t64，再开始发出任何对应的打印指令。
    Value *args = generateArguments(gen, stmt, 4, count);
    if (gen->failed)
    {
        return;
    }

    // 下标 2 是 STRCON。解码后 start 和 i 都以实际输出的字节为单位。
    // 【逐句】下标 2 是 STRCON，拿到解码结果 x、=、%、d、换行。start=0，arg=0，
    // 【逐句】分别计文本片段与实参。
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
        // 【逐句】扫描到 i=2 的百分号后，看下标 3 的 d，选择 IR_PRINT_INT；c 和 s
        // 【逐句】分别走字符和字符串输出。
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
        // 【逐句】当前 start=0、i=2，登记前两字节 x=。下一行使用参数 args[0].operand=t64，发
        // 【逐句】PRINT_INT，arg 变成 1。
        emitText(gen, format.bytes + start, i - start);
        emit(gen, op, args[arg++].operand, none, none);
        i++;
        // i 已越过百分号，下一段普通文本从说明符字母之后开始。
        // 【逐句】前一行 i++ 已把 i 从百分号移到 d，start 变成 4，也就是下一段文本的换行。
        start = i + 1;
    }
    if (arg != count)
    {
        gen->failed = 1;
    }
    if (!gen->failed && start < format.length)
    {
        // 【逐句】循环结束后发尾段。这里 length=5、start=4，只登记一个换行字节。
        emitText(gen, format.bytes + start, format.length - start);
    }
    // emitText 已将各片段复制进 IR 字符串表，原格式串缓冲区可以释放。
    // 【逐句】addIrString 已复制前缀和尾段字节，释放这一整块临时格式串不影响 s0 和 s1。
    free(format.bytes);
    free(args);
}
~~~

**手推 `printf("x=%d\n",x)`。** `generateArguments` 先保存 `args[0].operand=t64`。格式串的有效字节为 `[120,61,37,100,10]`，所以 `format.length=5`。

| 运行到哪一步 | `i`、`start`、`arg` 与实际 IR |
| --- | --- |
| 扫到百分号 | `i=2`、`start=0`、`arg=0`。`format.bytes[i+1]` 是 d，选 `IR_PRINT_INT`。 |
| `emitText(gen, format.bytes + start, i - start)` | 登记 `[120,61]`，发 `(PRINT_STRING, s0, -, -)`。 |
| `emit(gen, op, args[arg++].operand, none, none)` | 取旧 `arg=0`，发 `(PRINT_INT, t64, -, -)`，再把 `arg` 改为 1。 |
| `i++` → `start = i + 1` | `i` 从 2 到 3，`start` 从 0 改到 4。下一段文本始于换行。 |
| 循环结束后的 `emitText` | 长度 `5-4=1`，发 `(PRINT_STRING, s1, -, -)`。 |

### 3.7 控制流与函数整体

<a id="fn-generateCondition"></a>
#### 35. generateCondition

`词法分析/ir_gen.c:853`

翻译条件 `node`，`onTrue` 和 `onFalse` 分别指定真假出口。

~~~c
static void generateCondition(Generator *gen, const SyntaxNode *node,
                              IrOperand onTrue, IrOperand onFalse)
{
    if (gen->failed)
    {
        return;
    }
    int logicalAnd = isNode(node, "LAndExp");
    int logicalOr = isNode(node, "LOrExp");
    // 【逐句】Cond 的第一个孩子是实际逻辑表达式。没有逻辑运算符的包装层也只含一个孩子，
    // 【逐句】递归时沿用同一对真假目标。
    if (isNode(node, "Cond") || ((logicalAnd || logicalOr) && node->childCount == 1))
    {
        generateCondition(gen, node->children[0], onTrue, onFalse);
        return;
    }
    if (logicalAnd || logicalOr)
    {
        // && 仅在左侧为真时跳入右侧，|| 仅在左侧为假时跳入右侧。
        // 【逐句】遇到 A&&B 或 A||B 时，先给 B 的代码保留一个入口。综合样例 x>0&&x<10 的入口为 L2。
        IrOperand rightLabel = newLabel(gen);
        // 【逐句】下面两个参数决定左侧到哪里去：&& 的真出口给 rightLabel，假出口给 onFalse；||
        // 【逐句】的真出口给 onTrue，假出口给 rightLabel。
        generateCondition(gen, node->children[0],
                          logicalAnd ? rightLabel : onTrue,
                          logicalAnd ? onFalse : rightLabel);
        // 【逐句】把右侧入口放在右侧代码之前。目标运行时跳进来才会计算 B。
        mark(gen, rightLabel);
        generateCondition(gen, node->children[2], onTrue, onFalse);
        return;
    }

    // 在叶级条件处才计算普通表达式，按结果是否非零选择出口。
    Value condition = generateExpression(gen, node, 0);
    // 【逐句】对 x>0 这种叶级比较，若结果 t52 非零就跳到 L2。紧跟着的 jump(onFalse) 是零时走的路径。
    emit(gen, IR_BRANCH_NE, condition.operand, immediate(0), onTrue);
    jump(gen, onFalse);
}
~~~

**手推一次现有样例 `x>0 && x<10`。** 外层 `generateIf` 传入 `onTrue=L0`，`onFalse=L1`。右侧入口新分到 `L2`。因此第一次递归相当于用 `(L2,L1)` 翻译 `x>0`，产出 `(BRANCH_NE, t52, 0, L2)` 和 `(JUMP, -, -, L1)`。然后 `mark(L2)`，第二次递归用原来的 `(L0,L1)` 翻译 `x<10`。运行时当 `x=8` 两边都成立而进 `L0`；如果 `x=0`，先走 `JUMP L1`，右侧的比较指令被跳过。

<a id="fn-generateIf"></a>
#### 36. generateIf

`词法分析/ir_gen.c:889`

翻译 `if` 语句 `stmt`，包括可选的 `else`。

~~~c
static void generateIf(Generator *gen, const SyntaxNode *stmt)
{
    IrOperand onTrue = newLabel(gen);
    IrOperand end = newLabel(gen);
    // 有 else 时额外有 ELSETK 和一个 Stmt，省略 else 时假分支直接跳到出口。
    // 【逐句】无 else 共 5 个孩子。存在 else 时再加 ELSETK 和另一个 Stmt，所以数目为 7。
    int hasElse = stmt->childCount == 7;
    // 【逐句】没有 else 就把条件为假的出口设为 end。有 else 才给假分支单独分标签。
    IrOperand onFalse = hasElse ? newLabel(gen) : end;

    generateCondition(gen, stmt->children[2], onTrue, onFalse);
    mark(gen, onTrue);
    // 【逐句】下标 4 是真分支。若存在 else，真体后发 jump(end)；随后标记假标签并翻译下标 6 的语句。
    generateStatement(gen, stmt->children[4]);
    if (hasElse)
    {
        jump(gen, end);
        mark(gen, onFalse);
        generateStatement(gen, stmt->children[6]);
    }
    mark(gen, end);
}
~~~

**例子**

`if (x > 0) put_int(x);` 省略 `else` 时，条件的假目标直接是结束标签。

<a id="fn-generateWhile"></a>
#### 37. generateWhile

`词法分析/ir_gen.c:913`

翻译 `while` 语句 `stmt`，建立条件入口、循环体入口和出口。

~~~c
static void generateWhile(Generator *gen, const SyntaxNode *stmt)
{
    IrOperand head = newLabel(gen);
    IrOperand body = newLabel(gen);
    IrOperand end = newLabel(gen);

    // 【逐句】先标记条件入口。回跳或 continue 到 head 时，会重新执行后面的条件求值。
    mark(gen, head);
    generateCondition(gen, stmt->children[2], body, end);
    mark(gen, body);

    IrOperand outerBreak = gen->breakTarget;
    IrOperand outerContinue = gen->continueTarget;
    // break 跳出循环，continue 回到条件判断，重新决定是否进入循环体。
    // 【逐句】翻译这一层循环体时，break 使用 end，continue 使用 head。
    // 【逐句】先前的外层目标已存到两个局部变量中。
    gen->breakTarget = end;
    gen->continueTarget = head;
    generateStatement(gen, stmt->children[4]);
    // 【逐句】循环体翻译结束就恢复外层两个目标。内层循环结束后，外层后续语句的 break/continue
    // 【逐句】需要回到自己的目标。
    gen->breakTarget = outerBreak;
    gen->continueTarget = outerContinue;

    // 【逐句】正常走完循环体时回条件入口，下一条 mark(end) 定义条件失败或 break 跳到的位置。
    jump(gen, head);
    mark(gen, end);
}
~~~

**例子**

样例 `while (i < 12)` 中，进入循环尾部回跳会再次执行 `LOAD i` 和比较。`continue` 同样跳回这个条件入口。

<a id="fn-generateSwitch"></a>
#### 38. generateSwitch

`词法分析/ir_gen.c:941`

翻译 `switch` 语句 `stmt`，把选择值与 `case` 标签连接起来。

~~~c
static void generateSwitch(Generator *gen, const SyntaxNode *stmt)
{
    // 【逐句】选择表达式只在这里翻译一次。例如 switch(next()) 的调用结果保存在一个槽，后续各 case
    // 【逐句】比较复用它。
    Value selector = generateExpression(gen, stmt->children[2], 0);
    // 去掉 switch、左右括号、选择表达式和左右花括号后，剩下的都是分支。
    // 【逐句】固定孩子是 switch、左括号、Exp、右括号、左花括号、右花括号。其余直接孩子是各条
    // 【逐句】CaseStmt。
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
            // 【逐句】若 selector=2，则 case 2 的比较分支跳向对应 labels[i]。遇 default 时只记录
            // 【逐句】fallback，无需做相等比较。
            emit(gen, IR_BRANCH_EQ, selector.operand, match.operand, labels[i]);
        }
    }
    // 所有 case 比较均未命中时跳到 default，省略 default 时跳到出口。
    // 【逐句】所有比较都没跳时才走这里。fallback 默认为 end，存在 default 时已指向该分支入口。
    jump(gen, fallback);

    // case 体按源码顺序排列，缺少 break 时自然执行下一个 case。
    IrOperand outerBreak = gen->breakTarget;
    // 【逐句】switch 只改 break。它内部若有 continue，仍会跳所在循环的条件入口。之后各 case
    // 【逐句】按源顺序摆放，省略 break 时自然进入下一分支。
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
~~~

**例子**

例如 `switch (i) { case 1: x=1; case 2: x=x+2; break; default: x=0; }`。当 `i=1` 时，先把 `x` 置 `1`，自然落入 `case 2` 加 `2`，最后由 `break` 跳到出口。

<a id="fn-generateStatement"></a>
#### 39. generateStatement

`词法分析/ir_gen.c:1006`

以 `Stmt` 的第一个孩子为依据分派处理，`stmt` 是通过语义检查的语句节点。

~~~c
static void generateStatement(Generator *gen, const SyntaxNode *stmt)
{
    if (gen->failed)
    {
        return;
    }

    // 【逐句】根据首孩子分派。Block 交给 generateBlock，LVal 对应赋值，Exp
    // 【逐句】对应单独求值的表达式语句。空语句的首孩子是分号，不命中这些分支。
    const SyntaxNode *first = stmt->children[0];
    if (isNode(first, "Block"))
    {
        generateBlock(gen, first);
    }
    else if (isNode(first, "LVal"))
    {
        const Symbol *symbol = getSymbol(gen, first->children[0]);
        // 左值只求写入地址，右侧表达式才生成要写入的值。
        // 【逐句】a[1]='Z' 的左侧只算元素地址。下一行翻译 stmt 的第三个孩子得到右侧值，再发宽度 1
        // 【逐句】的 STORE。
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
        // 【逐句】return; 没有 Exp，因此用 none。return a[1]; 先调用表达式翻译读到元素值，
        // 【逐句】再把它放在 RETURN.arg1。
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
        // 【逐句】break 跳向当前记录的退出标签，continue 的下一分支则使用 continueTarget。printf、
        // 【逐句】if、while、switch 都调用各自的生成函数。
        jump(gen, gen->breakTarget);
    }
    else if (isNode(first, "CONTINUETK"))
    {
        jump(gen, gen->continueTarget);
    }
}
~~~

**例子**

`a[1] = 'Z';` 会产生数组地址和元素地址，再产生宽度为 `1` 的 `STORE`。在 `return a[1];` 中则先生成元素 `LOAD`，再将读出的值交给 `RETURN`。

<a id="fn-generateFunction"></a>
#### 40. generateFunction

`词法分析/ir_gen.c:1068`

翻译函数定义节点 `node`。`id` 为输出函数编号，主函数固定用 `0`。

~~~c
static void generateFunction(Generator *gen, const SyntaxNode *node, int id)
{
    IrOperand function = {IR_FUNCTION, id};
    // 保存入口指令的下标，指令数组扩容后仍可以通过该下标回填。
    // 【逐句】在追加 FUNC_BEGIN 前保存它将要占的下标。之后 IR 数组扩容也能通过这个下标找回同一指令。
    size_t entry = gen->program->size;
    // 【逐句】帧布局从偏移 8 开始。普通函数的 0、4 分别保存调用者的 $fp 和 $ra。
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
            // 【逐句】char 标量形参的本地槽宽度是 1。char[] 形参用本地槽保存地址，因此宽度为 4。
            object->width = object->isArrayParameter ? 4 : byteWidth(type);
            object->offset = reserveFrame(gen, 1, object->width);
            // PARAM 的 arg1 记录实参位置，result 指向本地形参槽。
            // 【逐句】twice 的首个形参 n 保存为 v9。这里先发 (PARAM, 0, -, v9)，再推进 position
            // 【逐句】以处理下一个形参。
            emit(gen, IR_PARAM, immediate(position++), none, reference);
        }
    }

    generateBlock(gen, findChild(node, "Block"));
    emit(gen, IR_FUNC_END, function, none, none);
    if (!gen->failed)
    {
        // 所有局部对象和临时值分配完成后，回填最终的栈帧大小。
        // 【逐句】函数体和所有临时槽分配完毕后，按八字节对齐总大小。例如游标到 20 时取 24。
        // 【逐句】然后写回先前 FUNC_BEGIN 的 arg2。
        int frame = (gen->frameBytes + 7) / 8 * 8;
        gen->program->data[entry].arg2 = immediate(frame);
    }
}
~~~

**例子**

实测 `twice` 的 `FUNC_BEGIN` 是 `(FUNC_BEGIN, f8, 24, -)`，`n` 在帧内偏移 `8`，先有 `(PARAM, 0, -, v9)` 再读 `n`、计算并返回。

<a id="fn-generateIr"></a>
#### 41. generateIr

`词法分析/ir_gen.c:1111`

IR 模块公开入口。`program` 是已经初始化的输出容器，`root` 是已通过前端检查的 `CompUnit`，`symbols` 是语义阶段符号表。

~~~c
int generateIr(IrProgram *program, const SyntaxNode *root, const SymbolTable *symbols)
{
    if (symbols->symbolCount > (size_t)INT_MAX ||
        symbols->symbolCount >= SIZE_MAX / sizeof(IrObject))
    {
        return 0;
    }
    // 符号编号从 1 开始。多留第 0 项，代码生成可直接用编号索引。
    // 【逐句】申请包含空白第 0 项的对象表，并把所有项清零。之后编号 10 可以直接访问 objects[10]。
    program->objects = calloc(symbols->symbolCount + 1, sizeof(IrObject));
    if (program->objects == NULL)
    {
        return 0;
    }
    program->objectCount = symbols->symbolCount + 1;

    Generator gen = {.program = program, .symbols = symbols};
    size_t firstFunction = 0;
    // 【逐句】从左到右处理 CompUnit 开头的一串全局声明。firstFunction 最后停在第一个函数节点。
    while (firstFunction < root->childCount && isNode(root->children[firstFunction], "Decl"))
    {
        generateDeclaration(&gen, root->children[firstFunction++]);
        if (gen.failed)
        {
            return 0;
        }
    }

    // main 先进入 .text，即使模拟器从首条指令开始运行也会进入主函数。
    // 【逐句】主函数在语法树最后。这里优先发 f0，保证 .text 中 main 的指令在普通函数之前。
    generateFunction(&gen, root->children[root->childCount - 1], 0);
    for (size_t i = firstFunction; i + 1 < root->childCount && !gen.failed; i++)
    {
        const SyntaxNode *node = root->children[i];
        int id = (int)findChild(node, "IDENFR")->symbolId;
        // 【逐句】随后为源文件中的普通函数发代码，id 取自语义绑定。即使 CALL f8 先出现，后面的 fn_8
        // 【逐句】定义也能在汇编时被解析。
        generateFunction(&gen, node, id);
    }
    return !gen.failed;
}
~~~

**例子**

综合样例中 `twice` 在 SysY 源码里先定义，生成的 IR 却从 `f0` 开始，`f8` 之后出现。`CALL f8` 通过编号引用后面定义的汇编标签。

<a id="mips-c"></a>
## 4. mips.c：从四元式到汇编

本节按 `mips.c` 中的定义顺序排列。点击函数名可以直接跳到源码和例子。

- **寄存器、栈与访存辅助函数**　[stackAccess](#fn-stackAccess) · [adjustStack](#fn-adjustStack) · [loadValue](#fn-loadValue) · [saveTemporary](#fn-saveTemporary) · [loadAddress](#fn-loadAddress) · [objectAccess](#fn-objectAccess)
- **数据段与函数边界**　[writeData](#fn-writeData) · [beginFunction](#fn-beginFunction) · [endFunction](#fn-endFunction)
- **运算、读写与后端入口**　[writeBinary](#fn-writeBinary) · [writeIo](#fn-writeIo) · [writeInstruction](#fn-writeInstruction) · [writeMips](#fn-writeMips)

### 4.1 寄存器、栈与访存辅助函数

<a id="fn-stackAccess"></a>
#### 01. stackAccess

`词法分析/mips.c:17`

向 `out` 写一条基址访存。`op` 指定读写指令，`reg` 是数据寄存器，`base` 是基址寄存器，`offset` 是有符号字节偏移。

~~~c
static void stackAccess(FILE *out, const char *op, const char *reg,
                        const char *base, int offset)
{
    // 【逐句】常规 MIPS 访存编码里的偏移是 16 位有符号数。28 可直接编码，40000
    // 【逐句】必须分成地址计算和访存。
    if (offset >= -32768 && offset <= 32767)
    {
        // 【逐句】当 op=lw、reg=$t0、offset=28、base=$fp 时，这句写出 lw $t0, 28($fp)。
        fprintf(out, "    %s %s, %d(%s)\n", op, reg, offset, base);
    }
    else
    {
        // 【逐句】大偏移路径先把完整 offset 放进 $t8，再与 base 相加。最后访存使用 0($t8)，
        // 【逐句】偏移字段就不会超范围。
        fprintf(out, "    li $t8, %d\n    addu $t8, %s, $t8\n    %s %s, 0($t8)\n",
                offset, base, op, reg);
    }
}
~~~

**例子**

例如 `stackAccess(out,"lw","$t0","$fp",28)` 产生 `lw $t0, 28($fp)`。若偏移为 `40000`，会先 `li $t8,40000` 再加基址。

<a id="fn-adjustStack"></a>
#### 02. adjustStack

`词法分析/mips.c:35`

生成调整 `$sp` 的指令。`amount` 为调整的字节数，`out` 是汇编输出流。

~~~c
static void adjustStack(FILE *out, int amount)
{
    // 【逐句】零实参的 CALL 不需要调整栈指针，直接返回，输出中没有一条多余的 addiu。
    if (amount == 0)
    {
        return;
    }
    if (amount >= -32768 && amount <= 32767)
    {
        // 【逐句】twice 的帧大小为 24，入口 amount=-24，从 $sp 向低地址划出 24 字节；尾声 amount=24
        // 【逐句】将其回收。
        fprintf(out, "    addiu $sp, $sp, %d\n", amount);
    }
    else
    {
        // 【逐句】调整量超出 16 位时，先 li 再使用寄存器加法。
        fprintf(out, "    li $t8, %d\n    addu $sp, $sp, $t8\n", amount);
    }
}
~~~

**例子**

`twice` 的帧大小实测为 `24`，入口 `adjustStack(out,-24)` 分配本帧，尾声 `adjustStack(out,24)` 回收本帧。

<a id="fn-loadValue"></a>
#### 03. loadValue

`词法分析/mips.c:55`

把 `operand` 对应的值装到目标寄存器 `reg`，指令输出到 `out`。

~~~c
static void loadValue(FILE *out, const char *reg, IrOperand operand)
{
    // 【逐句】比如 PRINT_INT 的参数是整数 42，使用 li 把 42 装入目标寄存器。
    if (operand.kind == IR_IMMEDIATE)
    {
        fprintf(out, "    li %s, %d\n", reg, operand.value);
    }
    // 【逐句】例如 s0 的 value=0，这里拼标签 str_0，生成 la 将字符串地址交给寄存器。
    else if (operand.kind == IR_STRING)
    {
        fprintf(out, "    la %s, str_%d\n", reg, operand.value);
    }
    else
    {
        // 【逐句】对 t64，value=64 是偏移。若 reg=$a0，生成 lw $a0,64($fp)，
        // 【逐句】从槽内取出的可以是标量或地址。
        stackAccess(out, "lw", reg, "$fp", operand.value);
    }
}
~~~

**例子**

`PRINT_INT` 的 `t64` 产生 `lw $a0, 64($fp)`。`PRINT_STRING` 的 `s0` 产生 `la $a0, str_0`。

<a id="fn-saveTemporary"></a>
#### 04. saveTemporary

`词法分析/mips.c:75`

把 `reg` 的值写到 `temporary` 指定的四字节栈槽，输出到 `out`。

~~~c
static void saveTemporary(FILE *out, const char *reg, IrOperand temporary)
{
    // 【逐句】例如 temporary=t12、reg=$t0，把 $t0 的值存到 12($fp)。这里使用 t12 的 value 作偏移，
    // 【逐句】写入四字节。
    stackAccess(out, "sw", reg, "$fp", temporary.value);
}
~~~

**例子**

`MUL` 实测将低 32 位结果写入 `t12`，汇编对应 `sw $t0, 12($fp)`。

<a id="fn-loadAddress"></a>
#### 05. loadAddress

`词法分析/mips.c:84`

把 `address` 所指的存储地址装入 `reg`。`writer` 提供对象表和输出流。

~~~c
static void loadAddress(const MipsWriter *writer, const char *reg, IrOperand address)
{
    FILE *out = writer->out;
    // 【逐句】若 address=t36，此槽已经存着计算好的地址，loadValue 用 lw 取地址值。
    if (address.kind != IR_OBJECT)
    {
        loadValue(out, reg, address);
        return;
    }

    // 【逐句】若 address=v10，这行查 objects[10]，得到它的数据段标记或局部偏移。
    const IrObject *object = &writer->program->objects[address.value];
    if (object->isGlobal)
    {
        // 【逐句】全局或 static 对象通过自己的 obj_N 标签取得地址。
        fprintf(out, "    la %s, obj_%d\n", reg, address.value);
    }
    else if (object->offset <= 32767)
    {
        // 【逐句】若局部 a 的 offset=8，reg=$t0，就写出 addiu $t0,$fp,8，计算的是数组起点。
        // 【逐句】大偏移用下面的 li 加 addu。
        fprintf(out, "    addiu %s, $fp, %d\n", reg, object->offset);
    }
    else
    {
        fprintf(out, "    li %s, %d\n    addu %s, $fp, %s\n",
                reg, object->offset, reg, reg);
    }
}
~~~

**例子**

综合样例 `ADDR v10` 中 `a` 位于帧内 `8`，产生 `addiu $t0, $fp, 8`。若传入保存 `a[1]` 地址的 `t36`，用 `lw` 取出地址本身。

<a id="fn-objectAccess"></a>
#### 06. objectAccess

`词法分析/mips.c:113`

对目标 `address` 生成实际访存。`op` 是指令名，`reg` 为读写的寄存器，`writer` 提供当前状态。

~~~c
static void objectAccess(const MipsWriter *writer, const char *op, const char *reg,
                         IrOperand address)
{
    // 【逐句】如果是 v11 并且是局部对象，可直接查 offset：例 x 的 offset=28，生成 lw $t0,28($fp)。
    if (address.kind == IR_OBJECT)
    {
        const IrObject *object = &writer->program->objects[address.value];
        if (!object->isGlobal)
        {
            stackAccess(writer->out, op, reg, "$fp", object->offset);
            return;
        }
    }

    // 【逐句】全局对象或临时地址进入这里。先把有效地址送进 $t2，再用下一行的 0($t2) 读写。
    loadAddress(writer, "$t2", address);
    fprintf(writer->out, "    %s %s, 0($t2)\n", op, reg);
}
~~~

**例子**

综合样例 `(LOAD, v11, 4, t64)` 查得 `x` 位于 `$fp+28`，读值用 `lw $t0, 28($fp)`，然后由 `saveTemporary` 写到 `t64`。

### 4.2 数据段与函数边界

<a id="fn-writeData"></a>
#### 07. writeData

`词法分析/mips.c:135`

用 `program` 的字符串表和对象表生成 `.data`，写入 `out`。

~~~c
static void writeData(FILE *out, const IrProgram *program)
{
    fputs(".data\n", out);
    for (size_t i = 0; i < program->stringCount; i++)
    {
        const IrString *str = &program->strings[i];
        // 【逐句】i=0 对应 s0，汇编标签为 str_0。PRINT_STRING 会用 la 取得这个标签的地址。
        fprintf(out, "str_%d:\n", (int)i);
        // 用字节值传递文本，换行和引号无需再交给汇编器解释。
        for (size_t j = 0; j < str->length; j++)
        {
            fputs(j % 16 == 0 ? "    .byte " : ", ", out);
            // 【逐句】x= 两个字节会打印 120、61。循环只读 length 个有效字节，后面独立追加 .byte 0。
            fprintf(out, "%u", (unsigned int)str->bytes[j]);
            if (j % 16 == 15 || j + 1 == str->length)
            {
                fputc('\n', out);
            }
        }
        fputs("    .byte 0\n", out);
    }

    for (size_t i = 1; i < program->objectCount; i++)
    {
        const IrObject *object = &program->objects[i];
        // 【逐句】只让数据段对象进入输出。局部自动对象的位置由栈帧负责。
        if (!object->isGlobal)
        {
            continue;
        }

        if (object->width == 4)
        {
            // 【逐句】这里的 2 表示按 2 的 2 次方字节对齐，即四字节，方便后续 lw/sw。
            fputs("    .align 2\n", out);
        }
        fprintf(out, "obj_%d:\n", (int)i);
        for (size_t j = 0; j < object->initialCount; j++)
        {
            if (j % 16 == 0)
            {
                fputs(object->width == 1 ? "    .byte " : "    .word ", out);
            }
            else
            {
                fputs(", ", out);
            }
            fprintf(out, "%d", object->initial[j]);
            if (j % 16 == 15 || j + 1 == object->initialCount)
            {
                fputc('\n', out);
            }
        }
        // 【逐句】例如全局 int sizes[3]={2,4} 已写 .word 2,4。差一项、每项 4 字节，最终追加 .space
        // 【逐句】4。
        int padding = (object->length - (int)object->initialCount) * object->width;
        if (padding > 0)
        {
            fprintf(out, "    .space %d\n", padding);
        }
    }
}
~~~

**例子**

`s0: 120 61` 对应 `str_0:` 下的 `.byte 120, 61` 和 `.byte 0`。实测全局 `const int sizes[3]={2,4}` 的初值用 `.word 2, 4`，余下 4 字节走 `.space`。

<a id="fn-beginFunction"></a>
#### 08. beginFunction

`词法分析/mips.c:196`

翻译 `quad` 表示的 `FUNC_BEGIN`。同步更新 `writer` 的当前函数编号和帧大小。

~~~c
static void beginFunction(MipsWriter *writer, const IrQuad *quad)
{
    FILE *out = writer->out;
    writer->function = quad->arg1.value;
    // 【逐句】例如 (FUNC_BEGIN, f8, 24, -) 把当前函数设为 8，并把帧长设为 24。后续 PARAM
    // 【逐句】使用这个帧长。
    writer->frame = quad->arg2.value;
    if (writer->function == 0)
    {
        fputs("main:\n", out);
    }
    else
    {
        fprintf(out, "fn_%d:\n", writer->function);
    }
    // 帧大小由 IR 生成时回填，包含保存区、局部对象和临时槽。
    // 【逐句】先让 $sp 向低地址移动整帧大小。假设参数压完后 $sp=996，分配 24 字节后 $sp=972。
    adjustStack(out, -writer->frame);
    if (writer->function != 0)
    {
        // 递归和嵌套调用各有自己的返回地址及帧指针。
        // 【逐句】普通函数在新帧的起始两个字记录旧 $fp 和返回地址。此刻 $fp 还没被下面的 move 覆盖。
        fputs("    sw $fp, 0($sp)\n    sw $ra, 4($sp)\n", out);
    }
    // 【逐句】建立稳定的帧基址。这次 $fp 取 972，局部槽、形参槽和临时值都用相对它的偏移访问。
    fputs("    move $fp, $sp\n", out);
}
~~~

**例子**

`(FUNC_BEGIN, f8, 24, -)` 产生 `fn_8:` 和 `addiu $sp,$sp,-24`，接着保存寄存器并建立本帧基准。

<a id="fn-endFunction"></a>
#### 09. endFunction

`词法分析/mips.c:223`

按 `writer` 中当前函数编号和帧大小生成统一退出段。

~~~c
static void endFunction(const MipsWriter *writer)
{
    FILE *out = writer->out;
    // 【逐句】普通函数里的所有 RETURN 会跳到这个统一出口。例如 f8 汇合到 fn_end_8。
    fprintf(out, "fn_end_%d:\n", writer->function);
    if (writer->function == 0)
    {
        // 【逐句】主函数的尾声选择 MARS 的退出服务，使整个目标程序结束。
        fputs("    li $v0, 10\n    syscall\n", out);
    }
    else
    {
        // 从本帧起点取回旧 $fp 和 $ra，随后回收本帧并返回调用处。
        // 【逐句】普通函数先以自身帧起点为基准取回调用者的 $fp 和 $ra，随后按 frame 回收本帧，从
        // 【逐句】$ra 确定继续执行的位置。
        fputs("    move $sp, $fp\n    lw $fp, 0($sp)\n    lw $ra, 4($sp)\n", out);
        adjustStack(out, writer->frame);
        fputs("    jr $ra\n    nop\n", out);
    }
}
~~~

**例子**

`twice` 里的 `RETURN` 准备好 `$v0` 后跳 `fn_end_8`，尾声让调用者恢复执行并取返回值。

### 4.3 运算、读写与后端入口

<a id="fn-writeBinary"></a>
#### 10. writeBinary

`词法分析/mips.c:244`

把 `quad` 表示的二元运算写到 `out`。

~~~c
static void writeBinary(FILE *out, const IrQuad *quad)
{
    // 【逐句】统一把左、右输入送进 $t0、$t1。对于 MUL 3,4，先分别装入 3、4，再执行后面的运算。
    loadValue(out, "$t0", quad->arg1);
    loadValue(out, "$t1", quad->arg2);
    switch (quad->op)
    {
        case IR_ADD: fputs("    addu $t0, $t0, $t1\n", out); break;
        case IR_SUB: fputs("    subu $t0, $t0, $t1\n", out); break;
        // 【逐句】乘积最低的 32 位由 mflo 读回 $t0。若改为 DIV，商同样来自 LO；MOD 使用 mfhi
        // 【逐句】取余数。
        case IR_MUL: fputs("    mult $t0, $t1\n    mflo $t0\n", out); break;
        case IR_DIV: fputs("    div $t0, $t1\n    mflo $t0\n", out); break;
        case IR_MOD: fputs("    div $t0, $t1\n    mfhi $t0\n", out); break;
        case IR_EQ: fputs("    xor $t0, $t0, $t1\n    sltiu $t0, $t0, 1\n", out); break;
        case IR_NE: fputs("    xor $t0, $t0, $t1\n    sltu $t0, $zero, $t0\n", out); break;
        case IR_LT: fputs("    slt $t0, $t0, $t1\n", out); break;
        case IR_GT: fputs("    slt $t0, $t1, $t0\n", out); break;
        // 【逐句】先用右 < 左得到左 > 右的结果，再把 0/1 翻转，得到左 ≤ 右。
        case IR_LE: fputs("    slt $t0, $t1, $t0\n    xori $t0, $t0, 1\n", out); break;
        case IR_GE: fputs("    slt $t0, $t0, $t1\n    xori $t0, $t0, 1\n", out); break;
        default: return;
    }
    // 【逐句】所有运算都把结果写进 quad->result 指定的槽。例如乘法得 12，写入 t12 对应的 12($fp)。
    saveTemporary(out, "$t0", quad->result);
}
~~~

**例子**

`(MUL, 3, 4, t12)` 生成 `mult $t0,$t1`、`mflo $t0` 和 `sw $t0,12($fp)`。`a % b` 的不同之处在于 `div` 后取 `HI`。

<a id="fn-writeIo"></a>
#### 11. writeIo

`词法分析/mips.c:271`

把 `quad` 中的读写翻译成 MARS syscall，汇编写入 `out`。`serial` 是为辅助分支生成唯一名字的指令序号。

~~~c
static void writeIo(FILE *out, const IrQuad *quad, int serial)
{
    switch (quad->op)
    {
        case IR_READ_INT:
        case IR_READ_CHAR:
            // MARS 的 5 号服务读整数，12 号服务读字符，结果都出现在 $v0。
            // 【逐句】在执行 syscall 前用 $v0 选择整数读取 5 或字符读取 12。执行完后，$v0
            // 【逐句】保存的是读取结果。
            fprintf(out, "    li $v0, %d\n    syscall\n", quad->op == IR_READ_INT ? 5 : 12);
            if (quad->op == IR_READ_CHAR)
            {
                // 将读到的字符规范为 0 到 255 的无符号字节值。
                // 【逐句】读字符分支把结果收窄到低 8 位。紧接着的 saveTemporary 把读到的值存进 IR
                // 【逐句】结果槽。
                fputs("    andi $v0, $v0, 255\n", out);
            }
            saveTemporary(out, "$v0", quad->result);
            break;
        case IR_READ_STRING:
            // 【逐句】READ_STRING 的 arg2 是缓冲区长度。先把它装进 $a1，再判断能否读取。
            loadValue(out, "$a1", quad->arg2);
            // 非正长度跳过，长度为 1 时只写终止零字节，均不读取输入。
            fprintf(out, "    blez $a1, read_end_%d\n    nop\n", serial);
            loadValue(out, "$a0", quad->arg1);
            // 【逐句】前一个 blez 已跳过非正长度，因此这里 $a1-1=0 意味着长度恰好是 1。只写终止零。
            // 【逐句】大于 1 才跳到执行 8 号 syscall 的位置。
            fprintf(out, "    addiu $t0, $a1, -1\n    bne $t0, $zero, read_input_%d\n"
                         "    nop\n    sb $zero, 0($a0)\n    j read_end_%d\n    nop\n"
                         "read_input_%d:\n    li $v0, 8\n    syscall\nread_end_%d:\n",
                    serial, serial, serial, serial);
            break;
        case IR_PRINT_INT:
        case IR_PRINT_CHAR:
        case IR_PRINT_STRING:
            // 【逐句】在打印分支，这里给 $a0 装整数值、字符值或字符串地址；随后的服务号分别为 1、
            // 【逐句】11、4。
            loadValue(out, "$a0", quad->arg1);
            fprintf(out, "    li $v0, %d\n    syscall\n",
                    quad->op == IR_PRINT_INT ? 1 : quad->op == IR_PRINT_CHAR ? 11 : 4);
            break;
        default:
            break;
    }
}
~~~

**例子**

实测输入 `41` 时，`READ_INT` 初始化局部变量，随后 `PRINT_INT` 输出 `42`。`printf` 格式串里的换行会生成独立的 `PRINT_STRING`，例如 `printf("%d\n", x)`。

<a id="fn-writeInstruction"></a>
#### 12. writeInstruction

`词法分析/mips.c:312`

把一条 `quad` 翻译成汇编。`writer` 保存当前函数和输出状态，`serial` 用于辅助标签。成功返回 `1`，无法翻译返回 `0`。

~~~c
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
                return 0;
            }
            // 参数位于被调函数自己的帧之上，每个传入参数占 4 字节。
            // 【逐句】PARAM 的第 i 个实参位于本帧上方。twice 的 frame=24、i=0，先从 24($fp) 读，
            // 【逐句】再写到形参 n 的 8($fp)。
            int offset = writer->frame + 4 * quad->arg1.value;
            const IrObject *object = &writer->program->objects[quad->result.value];
            stackAccess(out, "lw", "$t0", "$fp", offset);
            stackAccess(out, object->width == 1 ? "sb" : "sw", "$t0", "$fp", object->offset);
            break;
        }
        case IR_ARG:
            loadValue(out, "$t0", quad->arg1);
            // 逆序压栈由生成器安排。这里每条 ARG 把一个字压入调用者栈。
            // 【逐句】ARG 先在 $t0 准备好值，然后向下划出一个参数字。sw $t0,0($sp) 把该值放进去。
            adjustStack(out, -4);
            fputs("    sw $t0, 0($sp)\n", out);
            break;
        case IR_CALL:
            fprintf(out, "    jal fn_%d\n    nop\n", quad->arg1.value);
            // 返回后由调用者回收参数区，arg2 是本次调用的实参数量。
            // 【逐句】CALL 的 jal 执行并返回后，arg2=1 让栈指针上移 4 字节。若有 result，下一句保存
            // 【逐句】$v0。
            adjustStack(out, 4 * quad->arg2.value);
            if (quad->result.kind != IR_NONE)
            {
                saveTemporary(out, "$v0", quad->result);
            }
            break;
        case IR_RETURN:
            // 普通函数将返回值送入 $v0，主函数的尾声负责结束目标程序。
            if (writer->function != 0 && quad->arg1.kind != IR_NONE)
            {
                // 【逐句】普通函数的 RETURN 有值时先设置 $v0。之后统一跳 fn_end_N，由尾声回收空间。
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
            // 【逐句】ADDR 取出对象地址进入 $t0，再保存为结果槽。这里查对象位置，后续 LOAD/STORE
            // 【逐句】才访问这块内存。
            loadAddress(writer, "$t0", quad->arg1);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_INDEX_BYTE:
        case IR_INDEX_WORD:
            loadValue(out, "$t0", quad->arg1);
            loadValue(out, "$t1", quad->arg2);
            if (quad->op == IR_INDEX_WORD)
            {
                // 四字节元素的下标乘 4，得到从数组基址开始的字节偏移。
                // 【逐句】INDEX_WORD 把下标左移两位等价于乘 4。INDEX_BYTE 跳过左移，
                // 【逐句】下一句直接把基址和字节偏移相加。
                fputs("    sll $t1, $t1, 2\n", out);
            }
            fputs("    addu $t0, $t0, $t1\n", out);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_ZERO:
        {
            // arg2 记录待清零的总字节数，按元素宽度递减，循环写入 0。
            // 【逐句】ZERO 查元素宽度，arg2 给总字节数。每轮用 sb 或 sw 写 0，地址加 width，
            // 【逐句】剩余字节减 width，直到变为 0。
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
            // 【逐句】LOAD 的 arg1 是读地址，arg2 为 1 时 lbu 会将字节零扩展。之后把读取结果写进
            // 【逐句】result。
            objectAccess(writer, quad->arg2.value == 1 ? "lbu" : "lw", "$t0", quad->arg1);
            saveTemporary(out, "$t0", quad->result);
            break;
        case IR_STORE:
            loadValue(out, "$t0", quad->arg1);
            // STORE 的 result 是目标地址，arg2 决定写低一个字节或完整四字节。
            // 【逐句】STORE 的 result 表示写地址，arg1 的值已装入 $t0。按 arg2 指定的宽度写出。
            objectAccess(writer, quad->arg2.value == 1 ? "sb" : "sw", "$t0", quad->result);
            break;
        case IR_TRUNC_CHAR:
            loadValue(out, "$t0", quad->arg1);
            // 掩码 255 只留下低 8 位，供显式 char 转换和 char 算术使用。
            // 【逐句】TRUNC_CHAR 保留低 8 位。例如 $t0 原为 300，这句后它变为 44，再由后面的 sw
            // 【逐句】写回临时槽。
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
            // 【逐句】JUMP 的目的地在 result，若编号为 2 就写出 j L2。nop 填跳转延迟槽。
            fprintf(out, "    j L%d\n    nop\n", quad->result.value);
            break;
        case IR_BRANCH_EQ:
        case IR_BRANCH_NE:
            loadValue(out, "$t0", quad->arg1);
            loadValue(out, "$t1", quad->arg2);
            // 短分支只跳过紧邻的 j，因此目标即使超过分支位移范围也可达。
            fprintf(out, "    %s $t0, $t1, branch_skip_%d\n    nop\n"
                         "    j L%d\n    nop\nbranch_skip_%d:\n",
                    // 【逐句】例如 IR_BRANCH_EQ 实际先发反向 bne，值不等就跳过紧邻的 j。
                    // 【逐句】值相等才执行 j 到真正的标签，避免短分支距离限制。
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
~~~

**例子**

实测 `(PARAM, 0, -, v9)` 在 `twice` 中先 `lw $t0,24($fp)` 从本帧上方读取传参，再 `sw $t0,8($fp)` 保存到形参 `n`。一个槽对应调用点的参数值，另一个槽对应本次函数调用的局部变量。

<a id="fn-writeMips"></a>
#### 13. writeMips

`词法分析/mips.c:443`

后端公开入口，将 `program` 写到已打开的 `output`。返回 `1` 表示写入成功，调用者关闭流。

~~~c
int writeMips(FILE *output, const IrProgram *program)
{
    if (program->size > (size_t)INT_MAX)
    {
        return 0;
    }
    // 【逐句】先按字符串表和对象表写 .data，并在下行开始 .text。
    writeData(output, program);
    fputs("\n.text\n.globl main\n", output);

    // 【逐句】在 writer 里保存本次输出流和输入 IR。遇到 FUNC_BEGIN 时再更新当前函数编号与帧大小。
    MipsWriter writer = {.out = output, .program = program};
    for (size_t i = 0; i < program->size; i++)
    {
        // 【逐句】每条四元式分配一个序号 i 供后端造辅助标签。只要其中一条翻译失败就返回 0。
        if (!writeInstruction(&writer, &program->data[i], (int)i))
        {
            return 0;
        }
    }
    // 【逐句】遍历完后确认写入流无错误。main 最后 fclose 时还能发现缓冲刷盘错误。
    return ferror(output) == 0;
}
~~~

**例子**

综合例中 `.data` 先输出 `x=` 与换行，`.text` 再输出 `main:` 和 `fn_8:`；它们是同一个 `IrProgram` 的数据表与指令表产生的。

<a id="review"></a>
## 5. 现场容易混淆的概念

### 5.1 带着这一组问题读源码

1. **`symbolId` 和 `$fp` 的偏移怎么区分？** `symbolId` 决定访问对象表的哪一项。对象表中的 `offset` 决定从当前帧的 `$fp` 往后多少字节。`v11` 对应对象编号 11，它在综合样例的偏移是 28。
2. **`IR_ADDR`、`IR_LOAD`、`IR_STORE` 各做什么？** `ADDR` 取得存储位置，`LOAD` 读该位置中的内容，`STORE` 往该位置写入。普通数组的存储位置直接给出基址，数组形参槽中的内容给出基址。
3. **为什么临时值和实参占 4 字节，而 `char` 对象只占 1 字节？** 临时槽和调用参数区统一以字为单位，可同时容纳 int、零扩展后的字符和指针。字符对象仍按自己的宽度读写，`lbu` 和 `sb` 处理其一个字节。
4. **为什么同时使用 `$sp` 和 `$fp`？** 调用前压实参会移动 `$sp`。用 `$fp` 作固定基准，可以始终使用编译期算好的偏移找回局部变量和临时值。
5. **为什么整个帧大小要回填？** 进入函数时只知道保存区和形参的初始布局。函数体里的对象和中间值遍历完才分配齐全，所以 `generateFunction` 记住入口下标，最后填入总字节数。
6. **怎样保证 `printf("%d %d", f(), g())` 先求值再输出？** `generateArguments` 按源码顺序翻译全部实参并保存结果，`generatePrintf` 之后才扫描格式串、追加打印指令。期间临时槽保留已经产生的运行时结果。
7. **关闭 `--opt` 后，数组长度为什么仍可计算？** 数组长度等常量上下文直接以 `constant=1` 翻译，供布局使用。`--opt` 控制的是 IR 生成之后的常量折叠。
8. **打印 IR 时遇到 `vN`、`sN` 要去哪里查？** `ir.txt` 尾部的对象表和字符串表会按相同编号给出位置、宽度或字节。真正生成汇编时则由后端直接读取内存中对应的两张表。
9. **编译时为什么不用读取 `input.txt`？** 编译器把 `get_int`、`get_char` 转换成目标指令。实际输入发生在 MARS 运行汇编时，文件可重定向到目标程序的标准输入。
10. **什么时候 `generateIr` 会被跳过？** 前端用解析状态、语义遍历状态、词法错误计数和错误表共同把关。即使语法错误恢复后仍能构树，错误表里的条目也会阻止生成目标代码。

### 5.2 实测小例子：普通数组和数组形参

~~~c
char second(char p[]) {
    return p[1];
}
int main() {
    char a[2] = {'A', 'B'};
    printf("%c %c\n", a[1], second(a));
    return 0;
}
~~~

两次读取都得到 `B`。在 `main` 中，数组实际存放在 `a` 的对象槽，直接取对象地址。在 `second` 中，形参 `p` 的槽已经保存了调用者传来的地址，因此先读这个槽。

**main 中直接读 `a[1]`**

~~~text
(ADDR, v10, -, t24)
(INDEX_BYTE, t24, 1, t28)
(LOAD, t28, 1, t32)
~~~

**main 将 `a` 的起始地址传给 `second`**

~~~text
(ADDR, v10, -, t36)
(ARG, t36, -, -)
(CALL, f8, 1, t40)
~~~

**second 从 `p` 取出地址，再读 `p[1]`**

~~~text
(PARAM, 0, -, v9)
(LOAD, v9, 4, t12)
(INDEX_BYTE, t12, 1, t16)
(LOAD, t16, 1, t20)
(RETURN, t20, -, -)
~~~

假设 `a` 的起点是 `1008`，那么第一次 `ADDR` 取得 `1008`，随后加 1 到 `1009`；第二次先从形参槽取出 `1008`，再加 1 到同一个位置。第二种路径里的第一次 `LOAD` 读 4 字节地址，最后一次 `LOAD` 读 1 字节字符。两次结果都由课程版 MARS 验证。

### 5.3 实测小例子：生成和优化的分界

~~~c
int main() {
    int x = 2 + 3 * 4;
    printf("%d\n", x);
    return 0;
}
~~~

我用同一份编译器分别运行 `--no-opt` 与 `--opt`，两次 MARS 都输出 `14`。相关 IR 如下。

**关闭优化**

~~~text
(MUL, 3, 4, t12)
(ADD, 2, t12, t16)
~~~

**开启优化**

~~~text
(MOVE, 12, -, t12)
(ADD, 2, t12, t16)
~~~

`t12` 的偏移保持相同，后续 `ADD` 继续从该槽取值。这个例子可以用来说明优化怎样保留后续指令的输入约定。

<a id="end-to-end"></a>
## 6. 最后从代码生成入口走完一次完整调用

用下面的实际样例。它经过重新编译并由课程版 MARS 验证，输出为 `x=8`。

~~~c
int twice(int n) {
    return n * 2;
}
int main() {
    int a[2] = {3, 4};
    int x = twice(a[1]);
    if (x > 0 && x < 10) {
        printf("x=%d\n", x);
    }
    return 0;
}
~~~

### 6.1 编译器入口取得语法树和符号绑定

`parser.c` 的 C 入口 `main(int argc, char **argv)` 从参数获取优化开关，打开当前工作目录下的 `testfile.txt`，存好 token 后调用 `parseCompUnit(&parser)`。这个函数成功时，`parser.nodes[0]` 指向 `CompUnit`。

随后 `analyzeSemantics(&semantic, parser.nodes[0])` 在语法树上查作用域、类型和签名，并给标识符写入 `symbolId`。这回 `twice`、`n`、`a`、`x` 分别绑定到 `8`、`9`、`10`、`11`。调试的 `symbol.txt` 以作用域编号开头，所以它的第一列与这些符号编号各有用途。

~~~text
1 twice IntFunc
2 n Int
3 a IntArray
3 x Int
~~~

下面是源码中实际决定是否进入代码生成和怎样产出文件的段落。

`词法分析/parser.c:2042`

~~~c
// 【逐句】这里是前端通行条件。解析器可在缺分号时恢复并返回成功，所以还要同时检查词法错误计数与
// 【逐句】errors.size 均为 0。
int canOutputSymbols =
    result &&
    semanticOk &&
    lexicalErrorCount == 0 &&
    errors.size == 0;

// 用写模式清理历史输出。只有前端确认无错误才向文件写入本次代码。
int codegenOk = 1;
FILE *irOutput = IR_OUTPUT_ENABLED ? fopen("ir.txt", "w") : NULL;
// 【逐句】写模式会清空之前的目标文件。若本次输入有语义错误，下面跳过生成，留下空的 mips.txt，
// 【逐句】而非上次的汇编。
FILE *mipsOutput = fopen("mips.txt", "w");

if ((IR_OUTPUT_ENABLED && irOutput == NULL) || mipsOutput == NULL)
{
    codegenOk = 0;
}
else if (canOutputSymbols)
{
    IrProgram ir;
    initIrProgram(&ir);
    // 树提供语法结构和 symbolId，符号表提供每个编号的类型与签名。
    // 【逐句】&ir 传可写容器地址，parser.nodes[0] 传 CompUnit 根，&symbols 传已完成绑定的符号表。
    // 【逐句】生成器通过后两项计算对象和指令，写到第一项中。
    codegenOk = generateIr(&ir, parser.nodes[0], &symbols);
    if (codegenOk && enableOptimization)
    {
        // 优化就地修改 IR，后续两份输出都基于这份修改后的数据。
        // 【逐句】走这行前，IR 已生成成功且优化开关开启。它直接修改同一个 IrProgram，
        // 【逐句】写文件时才能看到折叠结果。
        optimizeIr(&ir);
    }
    if (codegenOk)
    {
        // 调试文件和 MIPS 后端都读取同一份 IR。
        // 【逐句】调试文件允许禁用，启用且写成功后才执行 && 右侧的 writeMips。两个输出使用同一个
        // 【逐句】&ir，后端直接读指令及数据表。
        codegenOk = (irOutput == NULL || writeIr(irOutput, &ir))
                 && writeMips(mipsOutput, &ir);
    }
    // 即使生成中途失败，也在这里回收已经分配的 IR 内存。
    // 【逐句】只要已经初始化过，就在这条路径释放它。生成失败时也会回收已经申请的对象、指令或字符串。
    freeIrProgram(&ir);
}
~~~

实际调用顺序可以沿这两条路线读：

~~~text
进入 IR 生成
  C main → initIrProgram → generateIr
  generateIr → generateFunction → generateBlock
  generateBlock → generateDeclaration 或 generateStatement

IR 生成返回成功
  C main → optimizeIr（开关启用时）
  C main → writeIr → writeIrData
  C main → writeMips → writeData / writeInstruction
  C main → freeIrProgram → 关闭输出流并写出诊断、清理前端数据
~~~

`semanticOk` 表示语义遍历完成，普通错误可记录在错误表中。只有四项同时通过，才开始生成 IR。实测把第 2 行的 `printf("OK");` 删去分号后，`error.txt` 得到 `2 i`，`ir.txt` 和 `mips.txt` 都是空文件。

### 6.2 数组和函数调用怎样进到 IR

生成器建立好对象表后，先处理全局声明，再生成主函数和普通函数。这个例子里，`main` 虽然在源文件结尾，生成的指令段仍先进入 `main:`。

主函数首先处理 `int a[2] = {3, 4};`。`generateDefinition` 取得长度 `2`、宽度 `4`，用 `reserveFrame` 让数组占 `$fp+8` 开始的 8 字节。随后对两个初值分别生成 `INDEX_WORD` 和 `STORE`。下一句 `int x = twice(a[1]);` 的关键 IR 是：

~~~text
(ADDR, v10, -, t32)
(INDEX_WORD, t32, 1, t36)
(LOAD, t36, 4, t40)
(ARG, t40, -, -)
(CALL, f8, 1, t44)
(STORE, t44, 4, v11)
~~~

这段调用路径是 `generateDefinition → generateExpression → generateCall → generateArguments → generateExpression → generateLVal`。在处理 `a[1]` 的 `generateLVal` 里，它再走 `generateAddress → arrayBase / indexAddress`，取得元素地址并发 `LOAD`。`t36` 保存地址，`t40` 保存读出来的 `4`。实参都准备好后，`ARG` 和 `CALL` 让运行时调用 `twice`，`STORE` 则把返回值写进 `x` 对应的 `v11`。

### 6.3 函数参数为什么能找到，结果怎么回来

`twice` 这一段的实际 IR 是：

~~~text
(FUNC_BEGIN, f8, 24, -)
(PARAM, 0, -, v9)
(LOAD, v9, 4, t12)
(MUL, t12, 2, t16)
(RETURN, t16, -, -)
(FUNC_END, f8, -, -)
~~~

假设 `main` 开始调用前的 `$sp` 和 `$fp` 都是 `1000`，可以手算一次实际调用约定：

| 时机 | 发生什么 |
| --- | --- |
| 调用者 `ARG` | `$sp` 减 4 到 `996`，在 `996` 保存实参 `4`。 |
| `jal fn_8` 后 | 进入被调函数。函数开头分配实测的 24 字节栈帧，新的 `$fp` 为 `972`，并保存旧帧指针与返回地址。 |
| `PARAM 0` | 从 `$fp + 24 + 4×0 = 996` 读到 `4`，写入 `n` 的本地栈槽 `$fp+8 = 980`。 |
| `RETURN` | 乘法结果 `8` 进入 `$v0`。统一尾声回收被调帧，恢复 `$fp` 与 `$ra`。 |
| 调用者恢复执行 | 把 `$sp` 再加 4，回收实参区，并把 `$v0` 送进 `t44`。然后 `STORE` 把它写入 `x`。 |

课程版 MARS 执行到这里时，`x` 已经是 `8`。`n` 的槽位与 `a[1]` 的位置分别属于不同的函数帧。多次调用 `twice` 时，各次调用使用自己的 `n`。

### 6.4 条件、打印和退出

条件 `x > 0 && x < 10` 的真实 IR 如下：

~~~text
(LOAD, v11, 4, t48)
(GT, t48, 0, t52)
(BRANCH_NE, t52, 0, L2)
(JUMP, -, -, L1)
(LABEL, -, -, L2)
(LOAD, v11, 4, t56)
(LT, t56, 10, t60)
(BRANCH_NE, t60, 0, L0)
(JUMP, -, -, L1)
(LABEL, -, -, L0)
(LOAD, v11, 4, t64)
(PRINT_STRING, s0, -, -)
(PRINT_INT, t64, -, -)
(PRINT_STRING, s1, -, -)
(LABEL, -, -, L1)
~~~

先用 `x > 0` 的结果决定是否跳入 `L2`。第一个条件失败就直接去 `L1`，整个 `if` 跳过。两个条件都成立才到 `L0` 打印。`generatePrintf` 发出三条打印操作，对应普通文本 `x=`、整数值 `8` 和换行。

MIPS 后端 `writeMips` 先写数据段，使 `str_0`、`str_1` 都有地址，再逐条翻译指令。在当前汇编里，打印整数会把 `t64` 里的值加载到 `$a0`，选择 1 号服务。最后 `RETURN` 跳到主函数尾声，由 10 号 syscall 结束目标程序。

~~~asm
lw $a0, 64($fp)
li $v0, 1
syscall
~~~

### 6.5 自己复现这条调用链

在单独的测试目录中把本节里的源程序保存成 `testfile.txt`。在该测试目录的 CMD 中运行以下命令。编译器从当前工作目录读取输入并写入输出。

~~~cmd
set "CODEGEN=E:\Users\daihao\Documents\junior-year-notes\作业文件夹\编译作业\文法解读实验\词法分析"
"%CODEGEN%\compiler.exe" --no-opt
type ir.txt
type mips.txt
java -jar "%CODEGEN%\mars-2026-BUAA.jar" mips.txt
~~~

这份样例自身无读入操作。若改成带 `get_int()` 或 `get_char()` 的程序，可在运行 MARS 的命令末尾加 `< input.txt`。对照 `ir.txt` 中的 `ADDR → LOAD → ARG → CALL → STORE`，再跟一遍 `mips.txt` 里的访存、`jal` 和返回寄存器，就看完了这个编译器从符号绑定到目标代码执行的闭环。
