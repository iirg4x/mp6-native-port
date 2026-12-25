"""Read-only location of optional retail fixtures shared with the game build."""
from pathlib import Path

from tools import build


DISC_FILES = (Path(build.MP6_DVD_FILES_ROOT) if build.MP6_DVD_ROOT_EXPLICIT else
              Path(build.BUILD_DIR) / 'disc-cache/orig/GP6E01/files')
