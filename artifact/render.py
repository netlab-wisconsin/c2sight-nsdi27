"""Run one plot script with the exact paper font, without installing it."""
from pathlib import Path
import runpy
import sys

from matplotlib import font_manager


def main():
    manager = font_manager.fontManager
    # A user-installed copy of another Inter release can change text extents.
    manager.ttflist[:] = [f for f in manager.ttflist if f.name != "Inter"]
    manager.addfont(Path(__file__).resolve().parent / "fonts/Inter-Medium.ttf")
    sys.argv = sys.argv[1:]
    sys.path[0] = str(Path(sys.argv[0]).parent)
    runpy.run_path(sys.argv[0], run_name="__main__")


if __name__ == "__main__":
    main()
