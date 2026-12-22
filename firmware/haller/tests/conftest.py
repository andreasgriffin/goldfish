import sys
from pathlib import Path

import pytest

HALLER = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(HALLER))


@pytest.fixture(scope="session")
def weights_dir(tmp_path_factory):
    """Board weights made once per session by haller/weights.py (download from the haller-2 release)."""
    import weights
    out = tmp_path_factory.mktemp("weights")
    weights.build(out)
    return out
