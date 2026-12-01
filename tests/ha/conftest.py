"""Tests of the Home Assistant integration (custom_components/trebucket).

Run from the repository root, in a virtualenv with
pytest-homeassistant-custom-component installed:

    python -m pytest tests/ha
"""

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

pytest_plugins = "pytest_homeassistant_custom_component"


@pytest.fixture(autouse=True)
def auto_enable_custom_integrations(enable_custom_integrations):
    yield
