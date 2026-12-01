"""Constants for the trebucket integration."""

from __future__ import annotations

DOMAIN = "trebucket"
DEFAULT_PORT = 7480

# How long a long poll for events waits on the server (it caps it at 25 s).
EVENTS_WAIT = 20
# The state and library are fetched afresh this often anyway.
STATE_INTERVAL = 60
LIBRARY_INTERVAL = 600
STATS_INTERVAL = 300

# The buttons a remote has (FrontBridge::keyNames()).
KEYS = [
    "up",
    "down",
    "left",
    "right",
    "enter",
    "back",
    "menu",
    "view",
    "home",
    "prev",
    "next",
    "x",
    "y",
]

POWER_ACTIONS = ["suspend", "reboot", "poweroff"]

SERVICE_LAUNCH = "launch"
SERVICE_DISC = "change_disc"
ATTR_GAME = "game"
ATTR_VERSION = "version"
ATTR_PROFILE = "profile"
ATTR_TARGET = "target"
ATTR_DRIVE = "drive"
