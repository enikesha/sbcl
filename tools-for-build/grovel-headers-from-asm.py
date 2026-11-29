#!/usr/bin/env python3
"""Render the Lisp declarations recorded by the ARM64 SDK header probe."""

import ast
from pathlib import Path
import sys


def render(record):
    kind, fields = record.split(maxsplit=1)
    if kind == "text":
        return ast.literal_eval(f"({fields})")
    if kind == "type":
        signed, width, template = fields.split(maxsplit=2)
        return ast.literal_eval(f"({template})").format(
            "signed" if int(signed) else "unsigned", int(width))
    number, name = fields.split(maxsplit=1)
    name = ast.literal_eval(name)
    number = int(number)
    if kind == "signed":
        return f"(defconstant {name} {number})\n"
    if kind == "unsigned":
        number %= 1 << 64
        return f"(defconstant {name} {number}) ; #x{number:x}\n"
    raise ValueError(f"unknown header probe record: {record}")


if __name__ == "__main__":
    prefix = "; SBCL-GROVEL "
    declarations = [
        render(line.removeprefix(prefix))
        for raw_line in Path(sys.argv[1]).read_text().splitlines()
        if (line := raw_line.strip()).startswith(prefix)
    ]
    if not declarations:
        sys.exit("The target compiler emitted no SDK header declarations.")
    sys.stdout.write("".join(declarations))
