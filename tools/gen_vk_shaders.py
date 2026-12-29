#!/usr/bin/env python3
"""Compiles the GS renderer's GLSL to SPIR-V for the Vulkan backend.

The OpenGL renderer (ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp) is the
single source of the shaders: they live there as raw strings and are put
together in Renderer::initGpuObjects. This script reads those strings,
assembles the same programs the same way, and compiles every stage with
glslangValidator in its relaxed Vulkan mode (-R: loose uniforms are gathered
into a default uniform block at binding 7, so the GL source
compiles unchanged). OpenGL
numbers buffers, uniform blocks and textures separately; Vulkan has one
numbering per set, so the kinds are moved apart (buffers by glslang's
--shift-*-binding, samplers by to_vulkan, which glslang's shift misses):

    uniform blocks  0..7     (the relaxed default block takes the next free)
    storage buffers 8..15    (GL SSBO binding n -> 8 + n)
    textures       16..31    (GL sampler binding n -> 16 + n)

Output: ps2xRuntime/src/lib/gs/vk/vk_shaders.inc, SPIR-V words as C arrays and
a table of programs. It is committed, so building the game needs no shader
compiler; run this after changing a shader in the GL renderer:

    python3 tools/gen_vk_shaders.py           # regenerate
    python3 tools/gen_vk_shaders.py --check   # fail if the .inc is stale
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE = os.path.join(ROOT, "ps2xRuntime/src/lib/gs/gpu/gs_gpu_renderer.cpp")
OUTPUT = os.path.join(ROOT, "ps2xRuntime/src/lib/gs/vk/vk_shaders.inc")

UBO_BASE, SSBO_BASE, TEXTURE_BASE = 0, 8, 16
DEFAULT_BLOCK_BINDING = 7


def raw_strings(text):
    """name -> contents of every `const char *kName = R"(...)";` in the file."""
    found = {}
    for match in re.finditer(r'const char \*(k\w+)\s*=\s*R"\((.*?)\)";', text, re.S):
        found[match.group(1)] = match.group(2)
    return found


def programs(s):
    """The programs of Renderer::initGpuObjects: name -> [(stage, source)]."""
    header = "#version 450 core\n" + s["kVramGlsl"]
    plain = "uniform vec2 u_targetSize;\n"
    if plain not in s["kVertexShader"]:
        sys.exit("kVertexShader changed: update programs() to match initGpuObjects")
    draw_vertex = s["kVertexShader"].replace(plain, s["kDrawParamsGlsl"], 1)
    # As Renderer::buildDrawProgram with the texel pool. v_texel names the
    # texture of a primitive in a run of draws, which this backend has not.
    body = "void main()\n{\n"
    if body not in draw_vertex or "//PACK_CASES\n" not in s["kFragmentShader"]:
        sys.exit("the draw shaders changed: update programs() to match buildDrawProgram")
    draw_vertex = draw_vertex.replace(body, "flat out uint v_texel;\n" + body + "    v_texel = 0u;\n", 1)

    # Whether a draw has tests that drop pixels is a constant of the pipeline
    # here: without a discard in the shader the GPU tests depth before shading.
    fragment = s["kFragmentShader"].replace("//PACK_CASES\n", "", 1)
    for test in ("    if (u_ate != 0)\n", "    if (u_date != 0)\n"):
        if fragment.count(test) != 1:
            sys.exit("kFragmentShader's tests changed: update programs()")
        fragment = fragment.replace(test, test.replace("(u_", "(kTests && u_"), 1)
    constants = "layout(constant_id = 0) const bool kTests = true;\n"

    def draw(kind, factor=1):  # Renderer::DrawKind, and FACTOR_OUT
        defines = f"#define TEXEL_POOL 1\n#define PACK_UNITS 0\n#define DRAW_KIND {kind}\n#define FACTOR_OUT {factor}\n"
        return [("vert", draw_vertex),
                ("frag", header + defines + s["kDrawParamsGlsl"] + constants + fragment)]

    full = s["kFullscreenVertexShader"]
    return {
        "draw": draw(0),
        "drawPlain": draw(1),
        "drawTarget": draw(2),
        "drawPool": draw(3),
        "drawFixed": draw(0, 0),
        "drawPlainFixed": draw(1, 0),
        "drawTargetFixed": draw(2, 0),
        "drawPoolFixed": draw(3, 0),
        "loadColor": [("vert", full), ("frag", header + s["kLoadColorShader"])],
        "loadDepth": [("vert", full), ("frag", header + s["kLoadDepthShader"])],
        "resolve": [("comp", header + s["kResolveShader"])],
        "hostToLocal": [("comp", header + s["kHostToLocalShader"])],
        "localToLocal": [("comp", header + s["kLocalToLocalShader"])],
        "clutLoad": [("comp", header + s["kClutLoadShader"])],
        "compose": [("vert", full), ("frag", s["kComposeShader"])],
        "mask": [("vert", s["kVertexShader"]), ("frag", s["kMaskFragmentShader"])],
        "maskCopy": [("vert", s["kVertexShader"]), ("frag", s["kMaskCopyFragmentShader"])],
        "blur": [("vert", full), ("frag", s["kBlurShader"])],
        "synth": [("vert", full), ("frag", s["kSynthShader"])],
        "maskSnap": [("vert", full), ("frag", s["kMaskSnapShader"])],
    }


def to_vulkan(source):
    """The few GL-only spellings Vulkan GLSL names differently."""
    source = re.sub(r"\bgl_VertexID\b", "gl_VertexIndex", source)
    # A GL sampler without a binding reads texture unit 0 (kMaskCopyFragmentShader
    # is bound with glBindTextureUnit(0, ...)); Vulkan needs it spelled out.
    source = re.sub(r"(?m)^(\s*)uniform\s+(sampler\w+)\s+(\w+)\s*;",
                    r"\1layout(binding = 0) uniform \2 \3;", source)
    # glslang's --shift-texture-binding leaves combined image samplers with
    # an explicit binding where they are: move them to 16 + GL unit here.
    source = re.sub(r"layout\(binding\s*=\s*(\d+)\)(\s*uniform\s+sampler)",
                    lambda m: f"layout(binding = {TEXTURE_BASE + int(m.group(1))}){m.group(2)}", source)
    source = re.sub(r"\bgl_InstanceID\b", "gl_InstanceIndex", source)
    return source


def compile_stage(stage, source, workdir, name):
    path = os.path.join(workdir, f"{name}.{stage}")
    out = path + ".spv"
    with open(path, "w") as f:
        f.write(to_vulkan(source))
    cmd = [
        "glslangValidator", "-V", "-R", "--target-env", "vulkan1.2", "-S", stage,
        "--shift-ubo-binding", str(UBO_BASE),
        "--shift-ssbo-binding", str(SSBO_BASE),
        # Loose GL uniforms (u_alphaPass, u_buffer, ...) are gathered into one
        # uniform block at binding 7 (this glslang lacks --set-block-backing,
        # which would make them push constants).
        "--set-default-uniform-block", "LooseUniforms", "0", str(DEFAULT_BLOCK_BINDING),
        "--auto-map-locations",
        "-q",  # reflection: the LooseUniforms member offsets
        "-o", out, path,
    ]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        sys.stderr.write(f"--- {name} ({stage}) failed:\n{result.stdout}{result.stderr}")
        return None
    validate = subprocess.run(["spirv-val", "--target-env", "vulkan1.2", out], capture_output=True, text=True)
    if validate.returncode != 0:
        sys.stderr.write(f"--- {name} ({stage}) spirv-val:\n{validate.stdout}{validate.stderr}")
        return None
    with open(out, "rb") as f:
        data = f.read()
    words = [int.from_bytes(data[i:i + 4], "little") for i in range(0, len(data), 4)]
    return words, loose_layout(result.stdout)


def loose_layout(reflection):
    """(block size, [(member, offset)]) of LooseUniforms from glslang -q output."""
    block_index, size = None, 0
    for line in reflection.splitlines():
        m = re.match(r"LooseUniforms: .*?size (\d+), index (\d+),", line)
        if m:
            size, block_index = int(m.group(1)), m.group(2)
    members = []
    if block_index is not None:
        section = reflection.split("Uniform block reflection:")[0]
        for line in section.splitlines():
            m = re.match(r"(\w+): offset (\d+), .*?index (\d+),", line)
            if m and m.group(3) == block_index:
                members.append((m.group(1), int(m.group(2))))
    return size, sorted(members, key=lambda x: x[1])


def render(compiled):
    lines = [
        "// Generated by tools/gen_vk_shaders.py from gs_gpu_renderer.cpp. Do not edit.",
        "// SPIR-V of the GS renderer's programs for the Vulkan backend.",
        "",
    ]
    table = []
    loose = []
    for program, stages in compiled.items():
        for stage, words, (block_size, members) in stages:
            for member, offset in members:
                loose.append(f'    {{"{program}", "{stage}", "{member}", {offset}u, {block_size}u}},')
            symbol = f"k_{program}_{stage}"
            lines.append(f"static const uint32_t {symbol}[] = {{")
            for i in range(0, len(words), 8):
                lines.append("    " + ", ".join(f"0x{w:08x}u" for w in words[i:i + 8]) + ",")
            lines.append("};")
            table.append(f'    {{"{program}", "{stage}", {symbol}, sizeof({symbol}) / sizeof(uint32_t)}},')
    lines += ["", "static const ShaderBlob kShaderBlobs[] = {"] + table + ["};", ""]
    lines += ["// LooseUniforms (binding 7): program, stage, member, byte offset, block size.",
              "static const LooseUniform kLooseUniforms[] = {"] + loose + ["};", ""]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", action="store_true", help="fail if the committed output is out of date")
    args = parser.parse_args()
    with open(SOURCE) as f:
        strings = raw_strings(f.read())
    compiled = {}
    failed = False
    with tempfile.TemporaryDirectory() as workdir:
        for name, stages in programs(strings).items():
            compiled[name] = []
            for stage, source in stages:
                compiled_stage = compile_stage(stage, source, workdir, name)
                if compiled_stage is None:
                    failed = True
                    continue
                compiled[name].append((stage,) + compiled_stage)
    if failed:
        sys.exit("shader compilation failed")
    text = render(compiled)
    if args.check:
        current = open(OUTPUT).read() if os.path.exists(OUTPUT) else ""
        if current != text:
            sys.exit(f"{os.path.relpath(OUTPUT, ROOT)} is out of date: run tools/gen_vk_shaders.py")
        print("Vulkan shaders up to date")
        return
    with open(OUTPUT, "w") as f:
        f.write(text)
    count = sum(len(v) for v in compiled.values())
    print(f"wrote {os.path.relpath(OUTPUT, ROOT)}: {len(compiled)} programs, {count} stages")


if __name__ == "__main__":
    main()
