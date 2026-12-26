import fs from "node:fs/promises";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [reference, taskDir, skillDir, moduleDir] = process.argv.slice(2);
const artifact = await import(pathToFileURL(path.join(moduleDir, "@oai/artifact-tool/dist/artifact_tool.mjs")).href);
const { FileBlob, PresentationFile } = artifact;
const { makeSpeakerNotesParagraphs } = await import(pathToFileURL(
    path.join(skillDir, "container_tools/artifact_tool_utils.mjs")
).href);

const replacementsByName = {
    "标题": [["语义分析实现流程", "代码生成实现流程（MIPS）"]],
    "输入语法树": [["语法分析生成的语法树（CompUnit）", "通过语义检查的 CompUnit 与符号表"]],
    "语义初始化": [
        ["initSemanticContext：初始化上下文", "initIrProgram  初始化 IR 容器"],
        ["analyzeSemantics：创建全局作用域", "generateIr  建立对象表并处理全局声明"],
        ["registerBuiltins：登记库函数", "先生成 main，再生成普通函数"]
    ],
    "递归分派": [["analyzeNode：遍历并分派节点", "按节点类型递归生成四元式"]],
    "分派说明": [
        ["按节点类型选择分支", "通过 symbolId 查对象"],
        ["各分支递归检查子树", "局部对象记录帧内偏移"]
    ],
    "分支标题0": [["声明与函数", "声明与初始化"]],
    "分支说明0": [
        ["登记符号与函数签名", "generateDefinition"],
        ["检查同层重定义", "安排存储，处理初值"]
    ],
    "分支说明1": [
        ["推导类型，核对实参", "generateExpression"],
        ["检查赋值与数组访问", "生成取值、运算和调用"]
    ],
    "分支标题2": [["语句", "控制流与输出"]],
    "分支说明2": [
        ["检查 return、printf", "generateStatement"],
        ["检查跳转与重复标签", "生成标签、跳转和输出"]
    ],
    "分支标题3": [["嵌套块", "函数与栈帧"]],
    "分支说明3": [
        ["进入与退出作用域", "generateFunction"],
        ["形参与外层局部同层", "分配栈槽，回填帧大小"]
    ],
    "检查完成": [["全部节点检查完成，整理符号与错误", "IrProgram 保存四元式、对象表和字符串表"]],
    "统一输出": [
        ["输出 symbol.txt、error.txt", "writeMips  写出数据段和指令段"],
        ["有错误时 symbol.txt 留空", "生成 mips.txt，I/O 使用 MARS syscall"]
    ]
};

const presentation = await PresentationFile.importPptx(await FileBlob.load(reference));
if (presentation.slides.items.length !== 1) throw new Error("The reference should be one slide.");
const slide = presentation.slides.items[0];
const matchNames = new Set();
for (const shape of slide.shapes.items) {
    const replacements = replacementsByName[shape.name];
    if (!replacements) continue;
    if (matchNames.has(shape.name)) throw new Error("Nonunique reference shape " + shape.name);
    matchNames.add(shape.name);
    for (const [before, after] of replacements) {
        if (!shape.text.toString().includes(before)) throw new Error("Missing source text " + before);
        shape.text.replace(before, after);
        if (!shape.text.toString().includes(after)) throw new Error("Missing replacement " + after);
    }
}
if (matchNames.size !== Object.keys(replacementsByName).length) {
    throw new Error("Unmatched reference shapes: " +
        Object.keys(replacementsByName).filter(name => !matchNames.has(name)).join(", "));
}

slide.speakerNotes.text = makeSpeakerNotesParagraphs({
    cues: [
        "从输入框开始。编译器自己的 main 读取 testfile.txt。前端检查通过后，调用 generateIr，接收已经绑定 symbolId 的语法树和符号表。",
        "看左边两框。全局和 static 对象的初值记入对象表。以函数体的 int a = 1, b = a + 2; 为例，第二个定义依次生成 (LOAD, v8, 4, t16)、(ADD, t16, 2, t20) 和 (STORE, t20, 4, v9)。v 是对象编号，t 后面的数字是帧内偏移。",
        "讲控制流时可以举 &&。左边为真才跳到右侧标签，为假直接跳到假出口。printf 先翻译实参，再把普通文本和格式说明符分别发成打印四元式。",
        "讲栈帧时指出 reserveFrame 在编译时计算偏移。普通函数在运行时保存旧 $fp 和 $ra，局部对象与临时量用 $fp 加偏移访问。实参逆序压栈，PARAM 取入本地槽，返回值经 $v0 交给调用者。",
        "从四个分支下方收束。IR 可写到 ir.txt，--opt 可启用常量折叠。writeMips 先根据两个表写 .data，再翻译指令到 .text。编译器生成 mips.txt，目标程序运行时通过 MARS 的 syscall 读写。"
    ],
    sources: [
        "词法分析/parser.c，main 中的 generateIr、optimizeIr 和 writeMips 调用。",
        "词法分析/ir_gen.c，generateIr、generateDefinition、generateExpression、generateCondition、generateFunction。",
        "词法分析/mips.c，writeMips、writeData、writeInstruction、beginFunction、endFunction、writeIo。"
    ]
});
const preview = await presentation.export({ slide, format: "png", scale: 1 });
await fs.writeFile(path.join(taskDir, "draft-slide.png"), new Uint8Array(await preview.arrayBuffer()));
const layout = await slide.export({ format: "layout" });
await fs.writeFile(path.join(taskDir, "draft-layout.json"), await layout.text(), "utf8");
const draft = await PresentationFile.exportPptx(presentation);
await draft.save(path.join(taskDir, "candidate.pptx"));

