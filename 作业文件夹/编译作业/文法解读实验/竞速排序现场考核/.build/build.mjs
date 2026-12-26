import fs from "node:fs/promises";
import path from "node:path";
import { pathToFileURL } from "node:url";

const [reference, taskDir, skillDir, moduleDir] = process.argv.slice(2);
const artifact = await import(pathToFileURL(path.join(moduleDir, "@oai/artifact-tool/dist/artifact_tool.mjs")).href);
const { FileBlob, PresentationFile } = artifact;
const { makeSpeakerNotesParagraphs } = await import(pathToFileURL(
    path.join(skillDir, "container_tools/artifact_tool_utils.mjs")
).href);

const replacementsByName = {"\u6807\u9898": [["\u4ee3\u7801\u751f\u6210\u5b9e\u73b0\u6d41\u7a0b\uff08MIPS\uff09", "\u7ade\u901f\u6392\u5e8f\u4f18\u5316\u6d41\u7a0b\uff08MIPS\uff09"]], "\u8f93\u5165\u8bed\u6cd5\u6811": [["\u901a\u8fc7\u8bed\u4e49\u68c0\u67e5\u7684 CompUnit \u4e0e\u7b26\u53f7\u8868", "generateIr  \u751f\u6210\u56db\u5143\u5f0f"]], "\u8bed\u4e49\u521d\u59cb\u5316": [["initIrProgram  \u521d\u59cb\u5316 IR \u5bb9\u5668", "\u9ed8\u8ba4\u5f00\u542f\u4f18\u5316\uff0c--no-opt \u5173\u95ed\u4f18\u5316"], ["generateIr  \u5efa\u7acb\u5bf9\u8c61\u8868\u5e76\u5904\u7406\u5168\u5c40\u58f0\u660e", "optimizeIr  \u5148\u6309\u51fd\u6570\u4f18\u5316\u56db\u5143\u5f0f"], ["\u5148\u751f\u6210 main\uff0c\u518d\u751f\u6210\u666e\u901a\u51fd\u6570", "\u5185\u8054\u540e\u518d\u6b21\u4f18\u5316\uff0c\u6e05\u7406\u65b0\u589e\u7684\u5197\u4f59\u8ba1\u7b97"]], "\u9012\u5f52\u5206\u6d3e": [["\u6309\u8282\u70b9\u7c7b\u578b\u9012\u5f52\u751f\u6210\u56db\u5143\u5f0f", "\u56db\u5143\u5f0f\u4f18\u5316\u4e0e MIPS \u6307\u4ee4\u751f\u6210"]], "\u5206\u6d3e\u8bf4\u660e": [["\u901a\u8fc7 symbolId \u67e5\u5bf9\u8c61", "\u5de6\u4e24\u680f\u4f18\u5316\u56db\u5143\u5f0f"], ["\u5c40\u90e8\u5bf9\u8c61\u8bb0\u5f55\u5e27\u5185\u504f\u79fb", "\u53f3\u4e24\u680f\u4f18\u5316\u76ee\u6807\u4ee3\u7801"]], "\u5206\u652f\u6807\u98980": [["\u58f0\u660e\u4e0e\u521d\u59cb\u5316", "\u4f20\u64ad\u4e0e\u6d88\u9664"]], "\u5206\u652f\u8bf4\u660e0": [["generateDefinition", "propagate"], ["\u5b89\u6392\u5b58\u50a8\uff0c\u5904\u7406\u521d\u503c", "\u590d\u7528\u76f8\u540c\u8868\u8fbe\u5f0f\u7684\u7ed3\u679c"]], "\u5206\u652f\u6807\u98981": [["\u8868\u8fbe\u5f0f\u4e0e\u8c03\u7528", "\u63a7\u5236\u6d41\u7b80\u5316"]], "\u5206\u652f\u8bf4\u660e1": [["generateExpression", "controlFlow"], ["\u751f\u6210\u53d6\u503c\u3001\u8fd0\u7b97\u548c\u8c03\u7528", "\u5220\u9664\u4e0d\u53ef\u8fbe\u7684\u8c03\u7528"]], "\u5206\u652f\u6807\u98982": [["\u63a7\u5236\u6d41\u4e0e\u8f93\u51fa", "\u5bc4\u5b58\u5668\u5206\u914d"]], "\u5206\u652f\u8bf4\u660e2": [["generateStatement", "allocateRegisters"], ["\u751f\u6210\u6807\u7b7e\u3001\u8df3\u8f6c\u548c\u8f93\u51fa", "\u4f18\u5148\u5206\u914d\u7ed9\u5faa\u73af\u5e38\u7528\u53d8\u91cf"]], "\u5206\u652f\u6807\u98983": [["\u51fd\u6570\u4e0e\u6808\u5e27", "\u5faa\u73af\u4f18\u5316"]], "\u5206\u652f\u8bf4\u660e3": [["generateFunction", "planLoops"], ["\u5206\u914d\u6808\u69fd\uff0c\u56de\u586b\u5e27\u5927\u5c0f", "\u4fdd\u7559\u5165\u53e3\u5224\u65ad\uff0c\u5c3e\u90e8\u56de\u8df3"]], "\u68c0\u67e5\u5b8c\u6210": [["IrProgram \u4fdd\u5b58\u56db\u5143\u5f0f\u3001\u5bf9\u8c61\u8868\u548c\u5b57\u7b26\u4e32\u8868", "writeMips  \u5199\u51fa mips.txt\uff0c\u4ea4\u7ed9 MARS \u6267\u884c"]], "\u7edf\u4e00\u8f93\u51fa": [["writeMips  \u5199\u51fa\u6570\u636e\u6bb5\u548c\u6307\u4ee4\u6bb5", "A14 \u4ecd\u6253\u5370\u4e24\u6b21 int_fun"], ["\u751f\u6210 mips.txt\uff0cI/O \u4f7f\u7528 MARS syscall", "\u672c\u5730 FinalCycles \u4ece 496 \u964d\u81f3 109"]]};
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
    cues: ["\u8001\u5e08\u597d\uff0c\u6211\u7684\u7ade\u901f\u6392\u5e8f\u4f18\u5316\u5206\u4e24\u5c42\u3002\u524d\u7aef\u751f\u6210\u56db\u5143\u5f0f\u540e\uff0c\u5148\u5728\u4e2d\u95f4\u4ee3\u7801\u91cc\u51cf\u5c11\u91cd\u590d\u8ba1\u7b97\uff0c\u518d\u7531 MIPS \u540e\u7aef\u964d\u4f4e\u8bbf\u5b58\u548c\u8df3\u8f6c\u5f00\u9500\u3002", "\u5148\u770b\u5de6\u8fb9\u3002propagate \u4f20\u64ad\u5e38\u91cf\u3001\u590d\u7528\u8868\u8fbe\u5f0f\u7ed3\u679c\uff0ccontrolFlow \u6e05\u7406\u4e0d\u53ef\u8fbe\u8def\u5f84\uff0celiminate \u6839\u636e\u6d3b\u8dc3\u6027\u5220\u9664\u65e0\u7528\u8ba1\u7b97\u3002\u5185\u8054\u5c0f\u51fd\u6570\u4e4b\u540e\uff0c\u6211\u4f1a\u518d\u8dd1\u4e00\u904d\u8fd9\u4e9b\u6b65\u9aa4\u3002", "\u4e3e\u4e2a\u4f8b\u5b50\uff0c\u516c\u5f00\u6837\u4f8b A14 \u5199\u4e86\u56db\u6b21 int_fun\u3002\u7b2c\u4e00\u5904\u548c\u7b2c\u56db\u5904\u6ee1\u8db3\u77ed\u8def\u6761\u4ef6\uff0c\u4e0d\u4f1a\u6267\u884c\u3002\u4e2d\u95f4\u4e24\u5904\u5fc5\u987b\u6267\u884c\uff0c\u56e0\u4e3a\u51fd\u6570\u91cc\u6709\u6253\u5370\u3002\u5185\u8054\u628a\u51fd\u6570\u4f53\u653e\u5230\u8c03\u7528\u70b9\uff0c\u6240\u4ee5\u5373\u4f7f\u770b\u4e0d\u5230\u8fd9\u4e24\u6761\u8c03\u7528\uff0c\u8fd0\u884c\u65f6\u4ecd\u4f1a\u6253\u5370\u4e24\u6b21 int_fun\u3002", "\u518d\u770b\u53f3\u8fb9\u3002\u6211\u7ed9\u5faa\u73af\u91cc\u7684\u5f15\u7528\u66f4\u9ad8\u6743\u91cd\uff0c\u8ba9\u5e38\u7528\u53d8\u91cf\u4f18\u5148\u7559\u5728\u5bc4\u5b58\u5668\u91cc\u3002\u4e34\u65f6\u91cf\u6309\u751f\u5b58\u533a\u95f4\u5206\u914d\u5bc4\u5b58\u5668\uff0c\u8de8\u8c03\u7528\u65f6\u53ef\u4ee5\u56de\u5230\u6808\u69fd\u3002\u5bf9\u5408\u9002\u7684\u5faa\u73af\uff0c\u5148\u5224\u65ad\u80fd\u4e0d\u80fd\u8fdb\u5165\uff0c\u518d\u5728\u5faa\u73af\u5c3e\u90e8\u76f4\u63a5\u8df3\u56de\u5faa\u73af\u4f53\uff0c\u7701\u53bb\u6bcf\u8f6e\u7684\u65e0\u6761\u4ef6\u8df3\u8f6c\u3002", "\u6700\u540e\u6211\u7528\u540c\u4e00\u4efd\u8f93\u5165\u5bf9\u6bd4\u5f00\u5173\u4f18\u5316\u65f6\u7684\u8f93\u51fa\u548c\u5468\u671f\u3002A14 \u8f93\u51fa\u4e00\u81f4\uff0c\u52a8\u6001\u8bbf\u5b58\u4ece 128 \u6b21\u964d\u5230\u96f6\uff0c\u672c\u5730 FinalCycles \u4ece 496 \u964d\u5230 109\uff0c\u964d\u4f4e\u4e86\u7ea6\u767e\u5206\u4e4b\u4e03\u5341\u516b\u3002"], sources: ["词法分析/optimize.c、mips.c、parser.c","代码优化实验/交付/FinalCycles.csv，A14"]
});
const preview = await presentation.export({ slide, format: "png", scale: 1 });
await fs.writeFile(path.join(taskDir, "draft-slide.png"), new Uint8Array(await preview.arrayBuffer()));
const layout = await slide.export({ format: "layout" });
await fs.writeFile(path.join(taskDir, "draft-layout.json"), await layout.text(), "utf8");
const draft = await PresentationFile.exportPptx(presentation);
await draft.save(path.join(taskDir, "candidate.pptx"));

