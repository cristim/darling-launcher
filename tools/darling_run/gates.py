# SPDX-License-Identifier: GPL-3.0-or-later
"""Disk and btrfs metadata floors, checked before a run starts and before each arm."""
import os
import re
import shutil

MOUNTINFO = "/proc/self/mountinfo"
BTRFS_SYSFS = "/sys/fs/btrfs"


def _mount_of(path):
    """(filesystem type, source device) of the mount that holds path."""
    real, best = os.path.realpath(path), ("", None, None)
    with open(MOUNTINFO, "r", encoding="utf-8", errors="surrogateescape") as handle:
        for line in handle:
            left, right = line.split(" - ", 1)
            point = re.sub(r"\\([0-7]{3})", lambda m: chr(int(m[1], 8)), left.split()[4])  # space is \040
            if (real == point or real.startswith(point.rstrip("/") + "/")) and len(point) >= len(best[0]):
                best = (point, *right.split()[:2])
    return best[1], best[2]


def _btrfs_metadata_pct(device):
    name = os.path.basename(os.path.realpath(device))
    for uuid in os.listdir(BTRFS_SYSFS):
        if os.path.exists(os.path.join(BTRFS_SYSFS, uuid, "devices", name)):
            values = []
            for item in ("bytes_used", "total_bytes"):
                with open(os.path.join(BTRFS_SYSFS, uuid, "allocation", "metadata", item), encoding="ascii") as handle:
                    values.append(int(handle.read()))
            return 100 * values[0] / values[1]
    raise OSError(f"no btrfs filesystem lists device {name}")


def floor_reason(config, checked_paths):
    """None when every floor holds for the filesystems of checked_paths, else the gate's name with its numbers."""
    for path in checked_paths:
        if config.disk_floor_mb is not None:
            free = shutil.disk_usage(path).free // (1024 * 1024)
            if free < config.disk_floor_mb:
                return f"disk {path} {free} MB free < {config.disk_floor_mb} MB"
        if config.btrfs_metadata_max_pct is None:
            continue
        kind, device = _mount_of(path)
        if kind != "btrfs":
            continue
        try:
            used = _btrfs_metadata_pct(device)
        except (OSError, ValueError, ZeroDivisionError) as error:
            return f"btrfs metadata {path} unreadable: {error}"
        if used > config.btrfs_metadata_max_pct:
            return f"btrfs metadata {path} {used:.1f}% > {config.btrfs_metadata_max_pct}%"
    return None
