import fs from "node:fs/promises";
import path from "node:path";
import { createHash } from "node:crypto";
import { pathToFileURL } from "node:url";

const [workspaceDir, taskDir, finalPath, reference, skillDir, python] = process.argv.slice(2);
const helpers = path.join(skillDir, "container_tools");
const { finalizePresentation } = await import(pathToFileURL(path.join(helpers, "artifact_tool_utils.mjs")).href);
const referenceSha256 = createHash("sha256").update(await fs.readFile(reference)).digest("hex");
const result = await finalizePresentation({
    workspaceDir,
    candidatePath: path.join(taskDir, "candidate.pptx"),
    finalPath,
    pythonExecutable: python,
    integrityValidatorPath: path.join(helpers, "inspect_presentation_package_integrity.py"),
    layoutValidatorPath: path.join(helpers, "inspect_presentation_layout_geometry.py"),
    layoutArgs: ["--expected-slide-size-emu", "15240000,8572500", "--validate-bullet-geometry"],
    requestedSlideCount: 1,
    sourceTemplatePath: reference,
    fontPolicy: { basis: "reference", families: ["SimSun"], referencePath: reference, referenceSha256 },
    verifyArtifactToolImport: true,
    receiptPath: path.join(taskDir, "validation.json"),
});
console.log(JSON.stringify(result, null, 2));

