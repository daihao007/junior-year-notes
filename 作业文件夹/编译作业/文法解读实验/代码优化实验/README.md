# 2026 MIPS 代码优化实验

## 提交对应关系

| 平台题目 | 交付目录中的文件 |
| --- | --- |
| 竞速排序的编译器提交入口 | 竞速排序_编译器源码.zip，根目录为 C 源码、头文件和 config.json |
| 2026优化前后中间代码目标代码提交 | testfile14_24373468_戴昊.zip，根目录只有四个 txt |
| 2026优化文章提交 | 优化文章.pdf，另有 docx、md 可编辑版，根据平台支持格式选一份 |
| 2026竞速排序 AI交互记录提交 | 竞速排序_AI交互记录.zip |

FinalCycles.csv 为本地统计。第二版与第三版对比.csv 是本次对比。两版优化对比.csv 保留了首版至第二版的历史数据。当前更新未上传，第二版备份_仅供回退.zip 保留了上次提交时的材料。学号和姓名沿用仓库作业中的 24373468 戴昊。公开程序取自 2026代码生成作业公共测试程序库-A/testcase14/testfile.txt，保留程序自身输出的 12345678。文件名中的分隔符按下划线处理。当前 IR 文件用 writeIr 的四元式、字符串表和对象表输出，尚未拿到课程另发的《编译技术实验中间代码输出格式说明》，交前需核对该项。

## 本地运行

进入词法分析目录，按编译命令.txt 重新编译。新版本要链接 optimize.c。编译器从当前目录读取 testfile.txt，不读取标准输入。不传参数默认优化。每次运行会重写 ir.txt、mips.txt。如果要保留两次结果，在独立目录运行，或另外保存输出。示例使用 Windows CMD，input.txt 仅供目标程序读取。

```cmd
gcc -Wall -Wextra -std=c11 parser.c token.c syntax_tree.c error_list.c symbol.c semantic.c ir.c ir_gen.c optimize.c mips.c -o compiler.exe
.\compiler.exe --no-opt
java -jar mars-2026-BUAA.jar mips.txt < input.txt
.\compiler.exe --opt
java -jar mars-2026-BUAA.jar mips.txt < input.txt
```

## 自动复测

在文法解读实验目录下运行以下命令，路径换成含 testcase1 到 testcase20 的文件夹。验证.py 使用 Python 3.9 以上、GCC、Java 和词法分析目录中的课程版 JAR。使用 --jar 可指定 JAR 路径。默认写到代码优化实验/复测，原来的输入和交付文件保持不变。

```powershell
python .\代码优化实验\验证.py "公开测试库目录"
python .\词法分析\语义分析\tests\run_regression.py
```

本地环境为 GCC 8.1、Java 25、mars-2026-BUAA.jar。67 个程序分为公开库 20 个、仓库 6 个、题面样例 1 个和专项样例 40 个。若本机没有 tmp/MIPS题面样例 则跳过这一个。两种模式都对照预期答案并逐字节比较原始输出。每轮从 instruction_statistics.json 读取 finalCycles。另有 64 项语义回归。第三版尚未在平台测试。

## 读代码的顺序

1. parser.c 中的 main 解析优化开关，在前端无错时生成四元式。ir_gen.c 的 generateDefinition 给对象表记录 isConst 和 isArray。
2. optimize.c 中的 optimizeIr 先按函数执行 optimizeFunctions，再由 inlineLeaves 选择满足条件的短叶函数内联，成功后重新执行传播和消除。propagate 做常量与复制传播、恒等式化简、基本块内公共子表达式消除。controlFlow 处理常量分支、跳转和可达性。eliminate 反向求活跃局部槽，删除死写入和无用临时计算。
3. mips.c 中的 allocateRegisters 使用加权引用计数与临时区间扫描。fastInstruction 处理寄存器操作和参数传递。fastBinary 处理常量运算。compareBranch 合并比较和跳转。loopTail 和 unrollFactor 分别处理条件回跳和定长循环展开，combineStore 和 foldAddress 处理写回和寻址，divideConstant 处理非二次幂常量除法。大函数使用保守的远跳转路径。reduceSum 和 reduceFill 识别受限的累加与数组遍历。数组基址与部分叶函数全局标量可驻留寄存器，可写全局量返回前写回。当前只在满足条件时外提基址和取值，未实现完整 GVN-GCM 或通用 LICM。
4. 先看公开 A14 的短路分支和 int_fun 内联后的 PRINT_STRING，再看 A19 的整数除法。优化前后均使用相同源文件和输入。

