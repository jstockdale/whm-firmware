#!/usr/bin/env python3
"""The esp-hub75 GDMA platform's drawing code, for a host build.

Reads <tree>/src/platforms/gdma/gdma_dma.cpp and writes, to stdout, the
part of its namespace a host can compile: every definition except the ones
that drive the hardware (LCD_CAM, GDMA, GPIO, the descriptor chain, the
brightness OE pass), each of those replaced by an empty stand-in. Nothing
the drawing functions run is rewritten - they are copied as published.

usage: extract.py <driver tree>
"""
import re
import sys

HW = {
    "~GdmaDma", "init", "configure_lcd_clock", "configure_lcd_mode",
    "configure_gpio", "start_transfer", "stop_transfer", "shutdown",
    "set_basis_brightness", "set_intensity", "flip_buffer",
    "validate_brightness_config", "initialize_buffer_internal",
    "initialize_blank_buffers", "set_brightness_oe_internal",
    "set_brightness_oe", "build_descriptor_chain_internal",
    "build_descriptor_chain", "calculate_bcm_timings",
}
STANDIN = {
    "~GdmaDma": "GdmaDma::~GdmaDma() {}",
    "init": "bool GdmaDma::init() { return true; }",
    "shutdown": "void GdmaDma::shutdown() {}",
    "start_transfer": "void GdmaDma::start_transfer() {}",
    "stop_transfer": "void GdmaDma::stop_transfer() {}",
    "set_basis_brightness": "void GdmaDma::set_basis_brightness(uint8_t) {}",
    "set_intensity": "void GdmaDma::set_intensity(float) {}",
    "flip_buffer": "void GdmaDma::flip_buffer() {}",
}

src = open(sys.argv[1] + "/src/platforms/gdma/gdma_dma.cpp").read()
a = src.index("namespace hub75 {")
body = src[a:]
# the file ends: '}  // namespace hub75' then '#endif  // CONFIG_IDF_TARGET_ESP32S3'
z = body.rindex("#endif")
body = body[:z]

out, i, n = [], 0, len(body)
defn = re.compile(r"^(?:[A-Za-z_][\w:<>*& ]*\s)?GdmaDma::(~?\w+)\s*\(", re.M)
dropped = set()
while True:
    m = defn.search(body, i)
    if not m:
        out.append(body[i:])
        break
    name = m.group(1)
    # the definition's start: the beginning of its line
    s0 = body.rfind("\n", 0, m.start()) + 1
    # its body: the first '{' after the parameter list, braces matched
    p = body.index("(", m.end() - 1)
    depth, k = 0, p
    while True:                     # past the parameter list
        c = body[k]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                break
        k += 1
    k += 1
    def skip(j):                    # spaces, newlines and comments
        while True:
            while body[j].isspace():
                j += 1
            if body.startswith("//", j):
                j = body.index("\n", j)
            elif body.startswith("/*", j):
                j = body.index("*/", j) + 2
            else:
                return j
    k = skip(k)
    while body[k] not in "{;:":     # const, override, attributes ...
        k += 1
        k = skip(k)
    if body[k] == ";":              # a declaration, not a definition
        out.append(body[i:k + 1])
        i = k + 1
        continue
    if body[k] == ":":              # a constructor's initializer list
        k = skip(k + 1)
        while True:
            while body[k] not in "({":
                k += 1
            close = ")" if body[k] == "(" else "}"
            opener = body[k]
            depth = 0
            while True:
                if body[k] == opener:
                    depth += 1
                elif body[k] == close:
                    depth -= 1
                    if depth == 0:
                        break
                k += 1
            k = skip(k + 1)
            if body[k] == ",":
                k = skip(k + 1)
                continue
            break
    b = k
    assert body[b] == "{", body[b:b + 40]
    depth, k = 0, b
    while True:
        c = body[k]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                break
        k += 1
    e = k + 1
    out.append(body[i:s0])
    if name in HW:
        dropped.add(name)
        if name in STANDIN:
            out.append(STANDIN[name] + "\n")
    else:
        out.append(body[s0:e])
    i = e
missing = (set(STANDIN) - dropped)
if missing:
    sys.exit("extract: expected hardware definitions not found: %s" % ", ".join(sorted(missing)))
sys.stdout.write("".join(out))
