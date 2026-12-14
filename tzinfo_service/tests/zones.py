"""Helpers for tests that depend on how the host's tzdata is installed."""

from pathlib import Path
from zoneinfo import TZPATH, available_timezones

# (alias, canonical) pairs from tzdata's 'backward' file. Some systems
# install tzdata without it, so no alias is guaranteed.
CANDIDATES = (
    ("Asia/Calcutta", "Asia/Kolkata"),
    ("US/Eastern", "America/New_York"),
    ("GB", "Europe/London"),
    ("UTC", "Etc/UTC"),
)


def _path(name: str) -> Path | None:
    for root in TZPATH:
        path = Path(root) / name
        if path.is_file():
            return path
    return None


def installed_alias() -> tuple[str, str] | None:
    """An installed alias that is the same TZif file as its zone, or None."""
    names = available_timezones()
    for alias, canonical in CANDIDATES:
        if alias in names and canonical in names:
            a, c = _path(alias), _path(canonical)
            if a and c and a.samefile(c):
                return alias, canonical
    return None
