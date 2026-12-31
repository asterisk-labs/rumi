#!/usr/bin/env python3
"""Copy or check the codecs and chains that the bindings take from GeoZL.

librumi has its own GeoZL, so writing a frame does not need the geozl packages.
The code that builds a chain is theirs, with the edits below.
"""

import argparse
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GEOZL = ROOT / "extern" / "geozl" / "bindings"
BINDINGS = ROOT / "bindings"
NOTE = "# tools/sync_chains.py copies this file from GeoZL. Change it there.\n\n"

# The names that geozl/chain.h and rumi.h give the same types.
C_TYPES = [
    (r"\bgeozl_codec_kind\b", "rumi_geozl_kind"),
    (r"\bgeozl_codec\b", "rumi_geozl_codec"),
]

# What a chain prints builds it again, and ``import geozl`` may not be there.
PYTHON_NAME = (r"(?<![\w./])geozl\.(?=chain\b|compress\b|openzl\b|[A-Z{])", "rumi.geozl.")

# A class of GeoZL stays as the second one, so a codec works in both R packages
# when a session loads the two and one masks the other.
R_CLASSES = [
    (r'class = "(geozl_\w+)"', r'class = c("rumi_\1", "\1")'),
    (r"\b(c|format|print)\.geozl_", r"\1.rumi_geozl_"),
    (r'(?<!["\w])geozl_(chain|compress)\b', r"rumi_geozl_\1"),
]

# Each copy, with the patterns to replace in it. All of them have to match.
COPIES = [
    ("python/geozl/_dtype.py", "python/rumi/geozl/_dtype.py", []),
    ("python/geozl/openzl.py", "python/rumi/geozl/openzl.py", [PYTHON_NAME]),
    ("python/geozl/_chain_codecs.py", "python/rumi/geozl/_chain_codecs.py", [
        *C_TYPES,
        PYTHON_NAME,
        (r"(from \._dtype import .*\n)from \._ffi import ffi, lib\n",
         r"from .._ffi import ffi, lib\n\1"),
        (r"lib\.geozl_2d_product_c\(", "lib.rumi_geozl_product("),
        (r"``geozl\.lossy\.fit_noise`` measures ``a`` and ``b`` on a sample of the\n"
         r"    product\. ",
         "``geozl.lossy.fit_noise`` in the geozl package measures ``a`` and\n"
         "    ``b`` on a sample of the product. "),
    ]),
    ("python/geozl/_chain.py", "python/rumi/geozl/_chain.py", [
        *C_TYPES[1:],
        PYTHON_NAME,
        (r"takes the codecs of geozl and", "takes the codecs of rumi.geozl and"),
        (r"Iterable, Iterator, Mapping", "Iterable, Mapping"),
        (r"(from \. import .*\n)(from \._chain_codecs import Codec, Group), _Predictor\n"
         r"from \._ffi import ffi, lib\n",
         r"from .._ffi import _check, ffi, lib\n\1\2\n"),
        (r'        err = ffi\.new\("char\[\]", 256\)\n'
         r"        if lib\.geozl_2d_chain_check_c\(chain\._to_c\(\), len\(chain\), err, "
         r"len\(err\)\):\n"
         r"            raise ValueError\(ffi\.string\(err\)\.decode\(\)\)\n",
         "        _check(lib.rumi_geozl_chain_check(chain._to_c(), len(chain)))\n"),
        # geozl.profile tries these.
        (r"\n\ndef candidates\((?s:.*)", ""),
    ]),
    ("r/R/openzl.R", "r/R/openzl.R", R_CLASSES[2:]),
    ("r/R/chain.R", "r/R/chain.R", [
        *R_CLASSES,
        (r"geozl_codec_kind in geozl/chain\.h", "rumi_geozl_kind"),
        (r"each geozl_codec of geozl/chain\.h", "each rumi_geozl_codec"),
        (r"\.Call\(geozl_r_product,", ".rumi_call(rumi_r_geozl_product,"),
        (r"\.Call\(geozl_r_chain_check,", ".rumi_call(rumi_r_geozl_chain_check,"),
        (r"  int64 <- \.codes(?s:.*?)call\. = FALSE\)\)\n",
         "  .rumi_call(rumi_r_integer64, value, name)\n"),
        (r'"geozl_chain\(%s\)"', '"rumi_geozl_chain(%s)"'),
        (r"\[geozl_profile\(\)\] tries the usual chains\n#' on a tile\.",
         "`geozl_profile()` in the geozl\n#' package tries the usual chains on a tile."),
        # geozl_profile() tries these.
        (r"\n# The lossless chains that are worth a try on a tile(?s:.*)", ""),
    ]),
    ("julia/src/codecs.jl", "julia/src/geozl/codecs.jl", []),
    ("julia/src/openzl.jl", "julia/src/geozl/openzl.jl", [
        (r"^    GeoZL\.OpenZL$", "    Rumi.GeoZL.OpenZL"),
    ]),
    ("julia/src/chain.jl", "julia/src/geozl/chain.jl", [
        (r"_sym\(:geozl_2d_product_c\)", "_sym(:rumi_geozl_product)"),
        (r"        buf = zeros\(UInt8, _ERR_SIZE\)\n"
         r"        rc = ccall\(_sym\(:geozl_2d_chain_check_c\), Cint,\n"
         r".*\n"
         r"        rc == 0 \|\| throw\(ArgumentError\(_errmsg\(buf\)\)\)\n",
         "        _check(ccall(_sym(:rumi_geozl_chain_check), Cint, (Ptr{_CCodec}, Csize_t),\n"
         "                     list, length(list)))\n"),
        (r"using GeoZL: ", "using Rumi.GeoZL: "),
        (r'^GeoZL\.chain\(', "Rumi.GeoZL.chain("),
        (r'"GeoZL\.', '"Rumi.GeoZL.'),
    ]),
]


def copy_of(source: str, edits: list[tuple[str, str]]) -> str:
    text = (GEOZL / source).read_text(encoding="utf-8")
    for pattern, replacement in edits:
        text, found = re.subn(pattern, replacement, text, flags=re.MULTILINE)
        if not found:
            raise SystemExit(f"{source} of GeoZL no longer has {pattern}")
    return NOTE + text


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    stale = []
    for source, target, edits in COPIES:
        path = BINDINGS / target
        text = copy_of(source, edits)
        if path.exists() and path.read_text(encoding="utf-8") == text:
            continue
        stale.append(target)
        if not args.check:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8", newline="\n")
    if args.check and stale:
        raise SystemExit("run make chains, because these differ from GeoZL\n  "
                         + "\n  ".join(stale))


if __name__ == "__main__":
    main()
