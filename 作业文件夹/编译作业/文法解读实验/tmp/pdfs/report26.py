from pathlib import Path
from playwright.sync_api import sync_playwright
import fitz,html
root=Path('output/pdf')
d=Path('tmp/pdfs/design26')
name='SysY编译器设计文档_研读草稿'
s="""<!doctype html><meta charset=utf-8><title>SysY 编译器设计文档 · 研读草稿</title><style>
@page{size:A4;margin:0}*{box-sizing:border-box}body{margin:0;background:#dbe4ea;color:#193345;font:11.2pt/1.72 'Microsoft YaHei'}section{margin:14px auto;background:white;width:210mm;min-height:297mm;padding:16mm 19mm 19mm;position:relative;break-after:page}section:last-of-type{break-after:auto}header,footer{font-size:9pt;color:#496476;display:flex;justify-content:space-between;border-bottom:1px solid #86a6ae;padding-bottom:7px}footer{position:absolute;bottom:11mm;left:20mm;right:20mm;border:0;border-top:1px solid #b6c7cc;padding-top:7px}h1{font-size:22pt;line-height:1.3;margin:22px 0 13px}h1 b{color:#13796f;margin-right:16px}h2{color:#116c69;font-size:13pt;margin:17px 0 4px}p{margin:5px 0 10px;text-align:justify}pre,aside{background:#eef6f5;border-left:3px solid #19827a;padding:10px 14px;margin:12px 0;font:10.5pt/1.65 'Microsoft YaHei';white-space:pre-wrap}pre{font-family:Consolas,monospace}table{border-collapse:collapse;width:100%;margin:12px 0;font-size:10.4pt;line-height:1.6}td{padding:7px 9px;border-bottom:1px solid #dae4e6}tr:first-child{background:#204659;color:white}td:first-child{white-space:nowrap}small{display:block;font-size:9pt;color:#526b7c;margin-top:15px}nav{position:sticky;top:0;z-index:2;background:#163b51;color:white;text-align:center;padding:10px}button{margin-left:16px;padding:5px 14px}a{color:#15625f} @media print{nav{display:none}section{margin:0}body{background:white;print-color-adjust:exact;-webkit-print-color-adjust:exact}}
section:last-of-type{font-size:10.7pt;line-height:1.58}section:last-of-type td{padding:5px 7px;font-size:9.9pt}section:last-of-type pre{line-height:1.32}section:last-of-type h2{margin-top:10px}</style><nav>点击正文编辑，修改后请下载副本。打印时选 A4，关闭页眉页脚。<button onclick="save()">下载修改版</button><button onclick="print()">打印 PDF</button></nav><script>function save(){let a=document.createElement('a');a.href=URL.createObjectURL(new Blob(['<!doctype html>'+document.documentElement.outerHTML],{type:'text/html;charset=utf-8'}));a.download='SysY设计文档_修改版.html';a.click()}</script>"""
def page(title,body):
 global s
 n=s.count('<section')+1
 s+=f'<section><header>编译技术实验　 /　 SysY 编译器设计文档<span>戴昊　24373468</span></header><main contenteditable="true"><h1><b>{n:02}</b>{title}</h1>'
 for line in body.strip().splitlines():
  t=line[0];v=line[1:];tag={'#':'h2','>':'aside','@':'small','!':'pre'}.get(t,'p')
  if t=='|':
   s+='<table>'+''.join('<tr>'+''.join('<td>'+html.escape(x)+'</td>' for x in row.split('/'))+'</tr>' for row in v.split('|'))+'</table>'
  elif t=='~':s+=v
  else:s+=f'<{tag}>'+html.escape((v if tag!='p' else line).replace('↵','\n'))+f'</{tag}>'
 s+=f'</main><footer>AI 辅助整理 · 研读草稿<span>SYSY　 /　 MIPS　　　　　　　　 {n:02}　 /　 08</span></footer></section>'
page('参考编译器介绍',"""
本文选取开源 C 编译器 chibicc 作为对照，重点看一个问题：从源文件读到的名字，经过哪些数据结构，最后才变成汇编中的地址？这个问题也决定了 SysY 编译器各模块之间需要传递哪些信息。
#1.1　从编译入口看整体结构
main.c 中的驱动程序负责处理命令行和编译流程。进入 cc1 后，源文件先被切分成单词，预处理器再处理宏和头文件。语法分析器将处理后的单词组织成函数和全局对象，后端遍历这些对象，分别生成数据段和代码段。需要目标文件或可执行文件时，驱动程序还会调用汇编器或链接器。
|文件/主要接口/阶段间传递的信息|tokenize.c/tokenize_file/读入文件，产生 Token 链表|preprocess.c/preprocess/展开宏，处理包含指令，返回单词流|parse.c、type.c/parse、add_type/建立对象和表达式树，补充类型信息|codegen.c/codegen/接收 Obj 链表，向指定文件流写入汇编
#1.2　对象、语法节点和类型的关系
chibicc.h 集中声明 Token、Obj、Node 和 Type。以函数里的局部变量 x 为例，声明对应一个 Obj，表达式中的变量节点通过 var 指向它。代码生成时，后端可以根据对象的存储位置形成地址，再根据类型选择读取宽度。同一个名字出现在不同作用域时，变量节点可以指向不同的对象。
#1.3　对本项目的启发
chibicc 的函数体保留在对象上，后端可以沿语法树生成 x86-64 汇编。课程实验还要求观察中间代码，因而在 SysY 的语法树和 MIPS 之间增加四元式。这样，遇到短路表达式输出错误时，可以先检查跳转和标签，再检查汇编里的分支指令。
~<small>参考源码　<a href="https://github.com/rui314/chibicc">rui314/chibicc</a>（main 分支）　<a href="https://github.com/rui314/chibicc/blob/main/main.c">main.c</a>　<a href="https://github.com/rui314/chibicc/blob/main/chibicc.h">chibicc.h</a>　<a href="https://github.com/rui314/chibicc/blob/main/codegen.c">codegen.c</a></small>
@本章为本次补做的源码对照。原有记录未证实项目早期曾参考 chibicc。下文的编码前设计依据阶段任务和交互记录回顾整理。
""")
page('编译器总体设计',"""
#2.1　编码前的模块划分
编译器用 C 实现，从 testfile.txt 读取一个 SysY 编译单元，最终输出供 MARS 执行的 mips.txt。各阶段都有可以单独核对的结果。例如，表达式的计算结果有误时，可以依次检查单词类别、运算符层次、四元式顺序和寄存器取值，逐步缩小出错范围。
>源文件 → TokenList → 语法树 → 带符号编号的语法树 → 四元式 → MIPS↵词法、语法和语义分析共用 ErrorList，前端检查通过后才进入代码生成。
#2.2　接口与文件组织
|模块/主要文件/数据与职责|驱动与识别/parser.c、token.c/扫描字符，管理单词序列，调用 parseCompUnit|树与错误/syntax_tree.c、error_list.c/组织子节点，保存行号和错误类别|语义检查/symbol.c、semantic.c/维护作用域，解析名字，检查类型和控制语句|中间代码/ir.c、ir_gen.c/管理 IrProgram，翻译声明、表达式和语句|优化与后端/optimize.c、mips.c/改写四元式，选择指令并输出 MIPS
#2.3　编码后的接口调整
词法实验最初可以边扫描边向文件写入结果。接入语法分析后，试探和回退都需要重复访问单词，因此在内存里保留 TokenList。终结符节点借用其中的单词指针，释放时要先销毁语法树，再释放单词表，否则树上的指针会提前失效。
语义分析完成后，generateIr 同时接收树根和符号表。树指出变量出现在哪里，符号表说明它的类型和身份。生成成功后，默认执行 optimizeIr，也可用 --no-opt 关闭优化。writeIr 和 writeMips 读取同一份结果，便于逐条对照。
#2.4　异常路径
程序能继续分析，不代表源程序合法。主流程还会检查词法错误数和错误表，保留诊断并阻止错误程序生成目标代码。调试时也要重新生成输出文件，避免把上次成功运行的结果误当成本轮结果。
@版本依据　代码优化实验 / 交付 / 竞速排序_编译器源码.zip。工作区另有改动，本稿按该归档版本描述。
""")
page('词法分析设计',"""
#3.1　编码前的设计
词法分析从逐字符读文件开始。先把字符分为名称、数字、引号、空白和运算符几类，再由各自的分支读完一个单词。扫描时同时维护行号，使后面的语法分析和语义分析能够直接定位源程序中的位置。
以 int intvalue = 7; 为例，读到 i 时还不能判断是否为关键字。先连续读入字母、数字和下划线，直到遇到不属于名称的字符，再把完整单词交给 getWordType。这样 intvalue 不会被拆成 int 和 value。
!INTTK int    IDENFR intvalue    ASSIGN =    INTCON 7    SEMICN ;
#3.2　实现后的修改
扫描指针最容易出错的位置是单词边界。读取运算符时先看下一个字符，能构成 != 等双字符运算符就一起消费，否则把多读的字符退回。斜杠还可能引出注释，扫描跨行注释时需要累计换行，即使注释本身不产生单词。
|输入片段/识别结果/需要保留的信息|a!=b/IDENFR、NEQ、IDENFR/两个运算符字符合成一个单词|a=7/IDENFR、ASSIGN、INTCON/预读的 7 仍要交给数字分支|1 & 1/记录 a 类错误，按 AND 继续/原文仍是单个 &，保留所在行号
后来将扫描结果接到 addToken，后续模块直接使用类别、原文和行号。fgetc 的结果采用 int 保存，确保能够区分输入字节和 EOF。交付包里的实际扫描循环在 parser.c 中，独立的 lexer.c 留在早期实验目录。
#3.3　AI 建议的评价与人工调整
交互记录显示，人工先完成文件读取，随后分步运行名称分类和运算符测试。AI 提供了字符分类、预读回退和单个逻辑符号的处理示例。分步实现便于发现漏读，但只检查一次正常输出，无法发现上次的错误是否残留。为此又进行了连续测试，先制造错误，再修正输入重跑，确认错误文件已经清空。
@核对依据　词法分析交互记录（10 月 6 日）及 parser.c 第 1518、1670、1948 行附近。
""")
page('语法分析设计',"""
#4.1　编码前的设计
采用递归下降分析。每个非终结符对应一个解析函数，从当前单词位置开始识别，成功后把识别到的部分组成节点。实现顺序从基本类型、数字和左值开始，再逐层加入表达式、声明、语句、函数定义，最后由 parseCompUnit 解析整个编译单元。
表达式按优先级分层。parseAddExp 先调用 parseMulExp 读取一项，再循环处理加减号和后续项。对 2+3*4，第二次读取乘法项时会把 3*4 整体读完。对 a-b-c，每次减法都沿用已经完成的左侧结果，因此得到 (a-b)-c。
#4.2　编码后的修改：让试探可以撤销
最初只要判断一段输入是否符合文法。增加语法树和错误恢复后，一次试探还会创建节点、记录错误。以标识符开头的两条语句为例，读完数组下标之前无法根据第一个单词决定采用哪条规则。
|输入/尝试识别左值后/parseStmt 的处理|a[i] = 1;/下一个单词是 ASSIGN/保留左值，继续读取右侧表达式和分号|a[i] + 1;/下一个单词是 PLUS/撤销试探，从 a 开始重新读取完整表达式
ParserMark 同时保存 pos、nodeCount 和 errorCount。rollbackParser 释放试探期间新建的树，恢复单词位置，并把错误表长度退回原值。只恢复 pos 会留下重复节点，甚至把已经放弃的分支中产生的错误带进最终结果。
#4.3　缺失符号与人工复核
对缺少分号、右圆括号和右方括号的情况，expectToken 分别记录 i、j、k，并尽量把当前单词留给后续规则。实测第 2 行的声明少了分号，第 3 行是赋值语句，最终只报告 2 i。
交互记录中，人工要求保留原 lexer.c，另建 parser.c，并完成基础表达式分支的编写和测试。AI 随后协助接入错误恢复和检查头文件。把缺失符号处理集中到一个函数方便维护，但不能对所有匹配失败都报错，否则正常的分支试探也会产生诊断。
@核对依据　语法分析交互记录（10 月 16—17 日）、parser.c 中的 rollbackParser、expectToken 和 parseStmt。
""")
page('语义分析设计',"""
#5.1　编码前的设计
语法分析可以确认 x=2; 是赋值语句，却无法仅凭这几个单词判断 x 是否声明过、是否允许修改。语义分析沿语法树访问声明和使用位置，在 SymbolTable 中保存名字、类型、所属作用域和函数签名等信息。SemanticContext 负责把符号表、错误表和当前分析环境传给各个处理函数。
#5.2　作用域如何影响名字查找
定义新名字时用 findSymbolInCurrentScope 检查同层重定义。使用名字时用 findSymbol 从当前层沿父作用域向外查找。作用域编号从 1 开始，因此访问编号为 id 的作用域时，对应的数组下标为 id-1。离开内层后，将当前编号恢复为父作用域编号。
!int x = 1;↵{ int x = 2; printf("%d", x); }↵printf("%d", x);
内层打印语句绑定第二个 x，离开块后，最后一条打印语句又绑定第一个 x。语义分析将查找到的编号写入标识符节点的 symbolId。中间代码生成时能够据此找到两个不同对象，即使它们的名字完全相同。
#5.3　编码后的修改
最初实现作用域操作后，还要保证遍历确实进入嵌套块。检查时发现 analyzeNode 漏掉了 Block 分支。补上分支后，普通嵌套块调用 analyzeBlock 并传入 1。进入函数时则先登记形参，再以 0 分析最外层函数体，使形参与同层局部变量共用一个作用域，防止错误地允许同名声明。
#5.4　AI 代码评价与人工修改
人工编写了 symbol.h 和作用域相关函数，并核对编号与下标的换算。AI 协助检查遍历分支，随后直接接入部分递归表达式分析。检查还找到了 main 返回条件中的一处逻辑错误：原先直接使用 symbolOutputOk，成功时反而可能返回非零值。交付版用 !symbolOutputOk 表示输出失败。
这些问题都能通过 C 编译。验证时要分别检查名字绑定、错误行号和进程返回值。本次对实参数量不符和常量赋值两个用例复测，结果分别为 3 d 和 3 h。
@核对依据　语义分析交互记录、symbol.c、semantic.c 第 98、1484—1486、1521 行附近。
""")
page('代码生成设计',"""
#6.1　编码前的设计
先建立独立的中间表示，再将其翻译为 MIPS。第一步选择只含字符串输出和 return 的小程序，验证从语法树收集字符串、生成四元式、输出汇编和运行 MARS 的完整过程。之后再加入变量、数组、条件跳转和函数调用。
IrProgram 集中保存四元式序列、字符串和对象信息。每条 IrQuad 有操作码及 arg1、arg2、result 三个字段。操作数的种类说明数值代表立即数、临时量、对象还是标签。不同指令对同一字段的解释不同。
|四元式实例/含义|MUL, 3, 4, t12/将 3 与 4 的乘积放入临时量 t12|STORE, t16, 4, v9/把 t16 写到对象 v9，写入宽度为 4 字节|BRANCH_NE, 0, 0, L2/两个值不相等才跳到 L2，本例不跳转|CALL, f8, 0, t20/调用无实参函数 f8，将返回值放入 t20
#6.2　编码后的修改：区分地址、值和控制流
左值在赋值语句左边表示写入位置，出现在右边则通常要读取内容。ir_gen.c 将地址计算和取值分开。数组访问还要考虑元素宽度，根据基址和下标计算地址，再选择相应的读取或写入指令。局部对象使用相对 $fp 的偏移，全局对象则通过标签定位。
条件表达式需要控制右侧是否执行。对 A && B，左侧为真才跳到计算 B 的标签，左侧为假直接去假出口。这样即使 B 含有函数调用，也不会提前产生输出。后端再把这些标签和跳转映射为 MIPS 分支。
#6.3　AI 代码评价与人工修改
记录中，人工先编写 ir.h、ir.c 和最小 MIPS 输出逻辑，AI 检查接口并协助扩展后续翻译。早期生成的汇编里，两处 $v0 被写成 &v0，入口声明写成了 .global main。它们都在 C 字符串中，GCC 无法判断字符串里的汇编是否合法。
根据检查结果修正寄存器拼写和 .globl main 后，重新生成汇编，记录显示 MARS 成功输出 Hello MIPS。这个过程说明，检查目标代码时必须使用本轮生成的文件，同时验证执行结果。
@核对依据　代码生成交互记录第 13—14 次用户消息附近，以及 ir.h、ir_gen.c、mips.c。
""")
page('代码优化设计',"""
#7.1　编码前的设计与基线
优化先解决临时量频繁写回栈的问题，再减少无用的计算和跳转。交互记录中的初始样例在两种开关下都是 5368 周期，其中有 1901 条访存指令。为了判断每轮修改是否有效，保留 --no-opt 路径，同一输入分别生成两份代码并核对运行输出。
#7.2　四元式和后端的修改
optimizeIr 先执行 optimizeFunctions，在函数内传播已知值，折叠常量，简化控制流并清除无用计算。符合条件的小型叶函数可以内联。若 inlineLeaves 确实展开了调用，程序会再做一轮函数内优化，消除新产生的参数拷贝和可合并的表达式。
分析一条指令是否可以删除时，必须按操作码判断读写关系。例如 STORE 的 result 是写入地址。如果把它一律看作新定义，就可能误删上游计算数组地址的指令。函数调用和输出也可能产生可见副作用，不能仅凭返回值未使用就删除。
后端为常用局部对象分配相对固定的寄存器，再按临时量的活跃区间复用寄存器。遇到跨函数调用仍需保留的值，分配时要考虑调用对临时寄存器的影响。数组实体仍需连续内存，适合缓存的是它的基址。
#7.3　优化结果与解释
|用例/基线周期/优化后周期/周期降幅/访存次数变化|A12/13622/1506.5/88.94%/5248 → 144|A14/496/109/78.02%/128 → 0|division/13291/6917/47.96%/2034 → 0
division 的执行指令数由 5490 增至 5896，但除法指令从 338 条降为 0。该例说明，指令数和加权周期可能朝不同方向变化，评价效果时需要同时查看指令类别和运行统计。
#7.4　AI 代码评价与人工参与
记录显示，优化实现和批量测试主要由 AI 完成。人工提供评测截图、比较不同轮次的反馈并决定继续优化。第二轮后又加入短函数内联等改动。现有记录无法确认人工逐行修改了哪些优化函数，因此将人工参与限定在有记录的测试反馈与方案选择上。
@数据来源　交付目录 FinalCycles.csv。表中为归档的本地统计，未将其视为平台成绩或本次重新测得的数据。
""")
page('联合测试与结果分析',r"""
#8.1　用一个程序验证优先级与短路求值
测试同时设置两个观察点。算术表达式的正确结果是 14。如果条件右侧的函数被错误执行，输出中还会出现 X。即使优化器能提前算出算术结果，也必须保留原程序对函数调用时机的约束。
!int f(){ printf("X"); return 1; }↵int main(){↵    int a; a = 2 + 3 * 4;↵    if (0 && f()) { a = 0; }↵    printf("%d\n", a); return 0;↵}
|本次实测/ir.txt 行数/mips.txt 行数/MARS 程序输出|--no-opt/29/81/14，随后换行|--opt/16/28/14，随后换行
未优化时，主函数先生成 MUL 和 ADD，随后比较 0 与 0。条件不成立，程序执行 JUMP L1，跳过 L2 后的 CALL。优化后主函数直接执行 PRINT_INT 14 和换行输出。函数 f 的定义仍在四元式文件中，但主函数不再调用它。因此，在输出文件里搜索 X 或函数标签，无法判断短路是否正确。
#8.2　前端错误定位
|独立用例/预期/实测 error.txt|第 2 行 if(1 & 1)return 1;/单独的逻辑符号/2 a|第 2 行 int x=1 后换行，第 3 行 x=x+1;/缺少分号/2 i|f 声明一个形参，第 3 行调用 f();/实参数量不符/3 d|第 2 行 const int x=1;，第 3 行 x=2;/修改常量/3 h
#8.3　验证范围
本次用 GCC 以 C11 模式编译归档源码，在独立目录运行，使用 mars-2026-BUAA.jar 验证目标程序。四个错误用例都命中了预期的行号和类别。两种优化模式下，正确程序输出一致，均没有打印 X。
文件行数只用来说明输出规模。四元式文件还包含字符串表与对象表，汇编文件也包含标签和伪指令。运行性能应以目标程序的动态统计为准。这组小样例不能覆盖所有输入，尤其不能单独证明循环优化和复杂别名场景的正确性。
@材料范围　词法、语法、语义、MIPS 代码生成及竞速排序五份 AI 交互记录，优化实验交付包与本次独立测试。
""")
p=root/(name+'.html');p.write_text(s,encoding='utf8')
with sync_playwright() as w:
 b=w.chromium.launch(channel='chrome');pg=b.new_page();pg.goto(p.resolve().as_uri());pg.emulate_media(media='print')
 print(pg.evaluate("[...document.querySelectorAll('section')].map(x=>[x.offsetHeight,Math.round(x.querySelector('footer').getBoundingClientRect().top-x.querySelector('main').getBoundingClientRect().bottom)])"))
 raw=pg.pdf(prefer_css_page_size=True,print_background=True,outline=True);b.close()
doc=fitz.open(stream=raw,filetype='pdf');print(len(doc))
from PIL import Image
sheet=Image.new('RGB',(4*246,2*346),'#bccbd3')
for i,pg in enumerate(doc):
 pix=pg.get_pixmap(matrix=fitz.Matrix(.4,.4));sheet.paste(Image.frombytes('RGB',(pix.width,pix.height),pix.samples),(i%4*246,i//4*346))
sheet.save(d/'review.png')
if len(doc)==8:
 doc.set_toc([[1,t,i+1] for i,t in enumerate('参考编译器介绍 编译器总体设计 词法分析设计 语法分析设计 语义分析设计 代码生成设计 代码优化设计 联合测试与结果分析'.split())])
 doc.save(root/(name+'.pdf'),garbage=4,deflate=True)

