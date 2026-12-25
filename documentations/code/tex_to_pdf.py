#!/usr/bin/env python3
"""Compile LaTeX (.tex) documents into PDF files."""

from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


DEFAULT_TEX = Path(__file__).resolve().parent.parent / "HLD.tex"


def find_compiler() -> tuple[str, list[str]]:
    """Return the first available LaTeX engine and its base CLI arguments."""
    if tectonic := shutil.which("tectonic"):
        return tectonic, []
    for engine in ("xelatex", "lualatex", "pdflatex"):
        if path := shutil.which(engine):
            return path, ["-interaction=nonstopmode", "-halt-on-error"]
    raise RuntimeError(
        "No LaTeX compiler found. Install 'tectonic', 'xelatex', 'lualatex', or 'pdflatex'."
    )


def _prepare_source_for_xetex(tex_path: Path, tmp_dir: Path) -> Path:
    """Create a temporary copy with LuaTeX-only babel directives adapted for XeTeX."""
    content = tex_path.read_text(encoding="utf-8")
    patched = content

    # Remove LuaTeX-only options from babel (bidi=basic, provide=*).
    patched = re.sub(
        r"\\usepackage\[([^\]]*)\]\{babel\}",
        lambda m: (
            "\\usepackage["
            + ", ".join(
                opt.strip()
                for opt in m.group(1).split(",")
                if opt.strip() and not re.match(r"^(bidi|provide)\s*=", opt.strip())
            )
            + "]{babel}"
        ),
        patched,
    )
    # Replace LuaTeX-only \babelprovide lines with a comment.
    patched = re.sub(
        r"^\s*\\babelprovide(?:\[[^\]]*\])?\{[^}]*\}\s*$",
        "% (removed LuaTeX-only \\babelprovide for XeTeX)",
        patched,
        flags=re.MULTILINE,
    )
    # Map \babelfont{rm}{Font} to fontspec's \setmainfont{Font}.
    patched = re.sub(
        r"\\babelfont(?:\[[^\]]*\])?\{rm\}(?:\[[^\]]*\])?\{([^}]*)\}",
        r"\\setmainfont{\1}",
        patched,
    )

    if patched == content:
        return tex_path
    tmp_tex = tmp_dir / tex_path.name
    tmp_tex.write_text(patched, encoding="utf-8")
    print("Note: Adapted LuaTeX-only babel directives for XeTeX in a temporary build copy.")
    return tmp_tex


def compile_tex(tex_path: Path, output_dir: Path | None = None) -> Path:
    """Compile tex_path to a PDF inside output_dir (defaults to tex_path's parent)."""
    tex_path = tex_path.resolve()
    if not tex_path.is_file():
        raise FileNotFoundError(f"TeX file not found: {tex_path}")

    out_dir = (output_dir or tex_path.parent).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    compiler, base_args = find_compiler()
    compiler_name = Path(compiler).name

    print(f"Using compiler: {compiler}")
    print(f"Compiling {tex_path} -> {out_dir}")

    with tempfile.TemporaryDirectory(prefix="tex_to_pdf_") as tmp:
        build_tex = tex_path
        if compiler_name in ("tectonic", "xelatex"):
            build_tex = _prepare_source_for_xetex(tex_path, Path(tmp))

        if compiler_name == "tectonic":
            cmd = [compiler, *base_args, "--outdir", str(out_dir), str(build_tex)]
            runs = 1
        else:
            cmd = [compiler, *base_args, f"-output-directory={out_dir}", str(build_tex)]
            # Run twice so cross-references, citations, and tables settle.
            runs = 2

        for attempt in range(1, runs + 1):
            result = subprocess.run(cmd, cwd=tex_path.parent, check=False)
            if result.returncode != 0:
                raise RuntimeError(
                    f"LaTeX compilation failed on pass {attempt}/{runs} (exit code {result.returncode})."
                )

    pdf_path = out_dir / f"{tex_path.stem}.pdf"
    if not pdf_path.is_file():
        raise RuntimeError(f"Expected output PDF was not created: {pdf_path}")

    print(f"Successfully generated: {pdf_path}")
    return pdf_path


def main() -> int:
    parser = argparse.ArgumentParser(description="Compile a LaTeX (.tex) file to PDF.")
    parser.add_argument(
        "tex_file",
        nargs="?",
        type=Path,
        default=DEFAULT_TEX,
        help="Path to the .tex file (default: documentations/HLD.tex)",
    )
    parser.add_argument(
        "-o",
        "--outdir",
        type=Path,
        default=None,
        help="Output directory for the PDF (default: same directory as the .tex file)",
    )
    args = parser.parse_args()

    try:
        compile_tex(args.tex_file, args.outdir)
    except (FileNotFoundError, RuntimeError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
