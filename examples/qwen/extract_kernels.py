"""Extract inline CUDA for tests; loadqwen.ylc remains the source of truth."""
from pathlib import Path
import sys

SOURCE_MARKER = "let layer_source = `\n"
END_MARKER = "`;"

source = Path(sys.argv[1]).read_text()
kernels = source.split(SOURCE_MARKER, 1)[1].split(END_MARKER, 1)[0]
Path(sys.argv[2]).write_text(kernels.replace(r"\{", "{").replace(r"\}", "}"))
