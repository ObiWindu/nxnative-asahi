#!/usr/bin/env python3
"""nxnative-asahi native desktop UI launcher (Qt6 / PySide6).

Follows the NX2Apple launcher's Dark Glass design for Asahi Linux:
- Near-black surfaces, cream accent and pill controls (palette after NX2Apple's
  `frontend-qt/nspb_qt/style.py` / design tokens)
- Top bar with centred Library / Builds / Settings / Saves segments
- Full-bleed hero of the selected game with key art and a Play pill
- Horizontal cover rail of the games in the library
- Build wizard wrapping scripts/build_asahi_from_nsp.py
- Per-game launch options and global settings, saves and local users
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import shlex
import sys
import tarfile
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, List, Optional

from PySide6.QtCore import QPointF, QProcess, QProcessEnvironment, QRectF, QSize, Qt, QTimer, QUrl, Signal
from PySide6.QtGui import (
    QColor,
    QDesktopServices,
    QFont,
    QFontMetrics,
    QLinearGradient,
    QPainter,
    QPainterPath,
    QPalette,
    QPen,
    QPixmap,
    QRadialGradient,
)
from PySide6.QtWidgets import (
    QApplication,
    QCheckBox,
    QComboBox,
    QDialog,
    QDialogButtonBox,
    QFileDialog,
    QFormLayout,
    QFrame,
    QGroupBox,
    QHBoxLayout,
    QHeaderView,
    QInputDialog,
    QLabel,
    QLineEdit,
    QListWidget,
    QListWidgetItem,
    QMainWindow,
    QMenu,
    QMessageBox,
    QPlainTextEdit,
    QProgressBar,
    QPushButton,
    QScrollArea,
    QSlider,
    QSpinBox,
    QStackedWidget,
    QTableWidget,
    QTableWidgetItem,
    QVBoxLayout,
    QWidget,
)

APP_NAME = "nxnative-asahi"
APP_VERSION = "0.2.0"

# ---- Dark Glass palette (NX2Apple design tokens) ----
BG = "#0e0e0f"
SURFACE = "#141416"
CARD = "#1a1a1c"
RAISED = "#202023"
BORDER = "#2a2a2d"
TEXT = "#f5f5f7"
MUTED = "#a1a1a8"
FAINT = "#787880"
ACCENT = "#fff0d6"
ACCENT_HOVER = "#fff6e6"
ACCENT_INK = "#000000"
GREEN = "#40d678"
AMBER = "#ffc73d"
DANGER = "#ff6b66"
DANGER_FILL = "#d23b36"
HAIRLINE = "rgba(255, 255, 255, 0.08)"
SEPARATOR = "rgba(255, 255, 255, 0.10)"
MONO = '"JetBrains Mono", "Cascadia Mono", "DejaVu Sans Mono", monospace'

DARK_QSS = f"""
QMainWindow, QWidget#root {{
    background-color: {BG};
    color: {TEXT};
    font-family: "Inter", "Noto Sans", "Cantarell", "Segoe UI", sans-serif;
    font-size: 10pt;
}}
QDialog, QMessageBox {{
    background-color: {SURFACE};
    color: {TEXT};
    font-family: "Inter", "Noto Sans", "Cantarell", "Segoe UI", sans-serif;
}}
QMessageBox QLabel, QDialog QLabel {{
    color: {TEXT};
}}
QToolTip {{
    background-color: {RAISED};
    color: {TEXT};
    border: 1px solid rgba(255, 255, 255, 0.14);
    border-radius: 6px;
    padding: 5px 9px;
}}
QMenu {{
    background-color: {RAISED};
    color: {TEXT};
    border: 1px solid rgba(255, 255, 255, 0.12);
    border-radius: 10px;
    padding: 6px;
}}
QMenu::item {{
    padding: 7px 18px;
    border-radius: 6px;
}}
QMenu::item:selected {{
    background-color: rgba(255, 255, 255, 0.11);
    color: #ffffff;
}}
QMenu::item:disabled {{
    color: {FAINT};
}}
QMenu::separator {{
    height: 1px;
    background-color: {SEPARATOR};
    margin: 5px 10px;
}}
QFrame#topBar {{
    background-color: {BG};
    border-bottom: 1px solid {HAIRLINE};
}}
QFrame#activityBar {{
    background-color: {SURFACE};
    border-top: 1px solid {HAIRLINE};
}}
QLabel {{
    background: transparent;
    color: {TEXT};
}}
QLabel#brandTitle {{
    font-size: 15pt;
    font-weight: 800;
    color: {TEXT};
    letter-spacing: 0.2px;
}}
QLabel#brandBadge {{
    background-color: rgba(255, 240, 214, 0.14);
    color: {ACCENT};
    border: 1px solid rgba(255, 240, 214, 0.30);
    border-radius: 7px;
    padding: 2px 7px;
    font-size: 8pt;
    font-weight: 700;
}}
QFrame#navPill {{
    background-color: {CARD};
    border: 1px solid {HAIRLINE};
    border-radius: 18px;
}}
QPushButton#navTab {{
    background: transparent;
    color: {MUTED};
    border: 1px solid transparent;
    border-radius: 15px;
    padding: 6px 18px;
    min-height: 18px;
    font-size: 9.5pt;
    font-weight: 600;
}}
QPushButton#navTab:hover {{
    color: {TEXT};
    background-color: rgba(255, 255, 255, 0.06);
}}
QPushButton#navTab:checked {{
    background-color: {ACCENT};
    color: {ACCENT_INK};
    border-color: {ACCENT};
    font-weight: 800;
}}
QLineEdit#search {{
    background-color: {SURFACE};
    border: 1px solid {HAIRLINE};
    border-radius: 15px;
    padding: 6px 14px;
    color: {TEXT};
}}
QLineEdit#search:focus {{
    border-color: rgba(255, 240, 214, 0.45);
}}
QLabel#heroTitle {{
    font-size: 32pt;
    font-weight: 800;
    color: {TEXT};
}}
QLabel#heroMeta {{
    font-size: 10pt;
    color: rgba(245, 245, 247, 0.72);
}}
QLabel#pageTitle {{
    font-size: 22pt;
    font-weight: 800;
    color: {TEXT};
}}
QLabel#sectionTitle {{
    font-size: 14pt;
    font-weight: 700;
    color: {TEXT};
}}
QLabel#sectionNote {{
    font-size: 9.5pt;
    color: {MUTED};
}}
QLabel#muted {{
    color: {MUTED};
}}
QLabel#faint {{
    color: {FAINT};
    font-size: 8.5pt;
}}
QLabel#mono {{
    color: {MUTED};
    font-family: {MONO};
    font-size: 9pt;
}}
QLabel#coverTitle {{
    color: {TEXT};
    font-size: 9.5pt;
    font-weight: 600;
    padding-top: 2px;
}}
QLabel#coverMeta {{
    color: {MUTED};
    font-size: 8.5pt;
}}
QFrame#card {{
    background-color: {CARD};
    border: 1px solid {HAIRLINE};
    border-radius: 12px;
}}
QFrame#subcard {{
    background-color: {RAISED};
    border: 1px solid {HAIRLINE};
    border-radius: 10px;
}}
QGroupBox {{
    background-color: {CARD};
    border: 1px solid {HAIRLINE};
    border-radius: 12px;
    margin-top: 12px;
    padding: 16px 14px 14px 14px;
    font-weight: 700;
}}
QGroupBox::title {{
    subcontrol-origin: margin;
    left: 14px;
    padding: 0 6px;
    color: {ACCENT};
}}
QLineEdit, QComboBox, QSpinBox, QPlainTextEdit {{
    background-color: #161618;
    border: 1px solid rgba(255, 255, 255, 0.10);
    border-radius: 9px;
    padding: 7px 10px;
    color: {TEXT};
    selection-background-color: {ACCENT};
    selection-color: {ACCENT_INK};
}}
QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QPlainTextEdit:focus {{
    border-color: rgba(255, 240, 214, 0.45);
}}
QLineEdit:disabled, QComboBox:disabled, QSpinBox:disabled {{
    color: {FAINT};
}}
QComboBox::drop-down {{
    border: none;
    width: 24px;
}}
QComboBox QAbstractItemView {{
    background-color: {RAISED};
    color: {TEXT};
    border: 1px solid rgba(255, 255, 255, 0.12);
    selection-background-color: rgba(255, 255, 255, 0.12);
    selection-color: #ffffff;
    outline: none;
}}
QCheckBox {{
    color: {TEXT};
    spacing: 8px;
}}
QPushButton {{
    background: rgba(255, 255, 255, 0.07);
    color: {TEXT};
    border: 1px solid rgba(255, 255, 255, 0.11);
    border-radius: 11px;
    padding: 7px 16px;
    min-height: 18px;
    font-weight: 600;
    font-size: 9.5pt;
    outline: none;
}}
QPushButton:hover {{
    background: rgba(255, 255, 255, 0.12);
    border-color: rgba(255, 255, 255, 0.20);
}}
QPushButton:pressed {{
    background: rgba(255, 255, 255, 0.05);
}}
QPushButton:disabled {{
    background: rgba(255, 255, 255, 0.03);
    color: #5a5a62;
    border-color: rgba(255, 255, 255, 0.05);
}}
QPushButton#primaryBtn {{
    background-color: {ACCENT};
    color: {ACCENT_INK};
    border: 1px solid transparent;
    border-radius: 17px;
    padding: 8px 22px;
    min-height: 20px;
    font-size: 10pt;
    font-weight: 800;
}}
QPushButton#primaryBtn:hover {{
    background-color: {ACCENT_HOVER};
}}
QPushButton#primaryBtn:pressed {{
    background-color: #e8d7ba;
}}
QPushButton#primaryBtn:disabled {{
    background-color: #262523;
    color: #706d67;
}}
QPushButton#heroPlay {{
    background-color: {ACCENT};
    color: {ACCENT_INK};
    border: 1px solid transparent;
    border-radius: 19px;
    padding: 10px 30px;
    min-height: 24px;
    font-size: 11pt;
    font-weight: 800;
}}
QPushButton#heroPlay:hover {{
    background-color: {ACCENT_HOVER};
}}
QPushButton#heroPlay:pressed {{
    background-color: #e8d7ba;
}}
QPushButton#heroPlay:disabled {{
    background-color: rgba(255, 255, 255, 0.12);
    color: rgba(255, 255, 255, 0.40);
}}
QPushButton#heroSecondary {{
    background-color: rgba(26, 26, 28, 0.76);
    color: {TEXT};
    border: 1px solid rgba(255, 255, 255, 0.18);
    border-radius: 17px;
    padding: 8px 18px;
    min-height: 20px;
    font-size: 9.5pt;
    font-weight: 600;
}}
QPushButton#heroSecondary:hover {{
    background-color: rgba(40, 40, 44, 0.90);
    border-color: rgba(255, 255, 255, 0.30);
}}
QPushButton#heroMore {{
    background-color: rgba(26, 26, 28, 0.76);
    color: {TEXT};
    border: 1px solid rgba(255, 255, 255, 0.18);
    border-radius: 19px;
    padding: 0px;
    min-width: 38px;
    max-width: 38px;
    min-height: 38px;
    max-height: 38px;
    font-size: 14pt;
    font-weight: 700;
}}
QPushButton#heroMore:hover {{
    background-color: rgba(40, 40, 44, 0.90);
    border-color: rgba(255, 255, 255, 0.30);
}}
QPushButton#chip {{
    background: rgba(255, 255, 255, 0.05);
    color: {MUTED};
    border: 1px solid {HAIRLINE};
    border-radius: 14px;
    padding: 5px 13px;
    min-height: 16px;
    font-size: 8.5pt;
    font-weight: 600;
}}
QPushButton#chip:hover {{
    color: {TEXT};
    background: rgba(255, 255, 255, 0.10);
}}
QPushButton#chip:checked {{
    background: rgba(255, 240, 214, 0.14);
    color: {ACCENT};
    border-color: rgba(255, 240, 214, 0.34);
}}
QPushButton#dangerBtn {{
    background-color: {DANGER_FILL};
    color: #ffffff;
    border: 1px solid rgba(255, 107, 102, 0.45);
    border-radius: 11px;
    padding: 7px 16px;
    min-height: 18px;
    font-weight: 600;
}}
QPushButton#dangerBtn:hover {{
    background-color: #e04640;
}}
QPushButton#dangerBtn:disabled {{
    background-color: rgba(210, 59, 54, 0.28);
    color: rgba(255, 255, 255, 0.42);
    border-color: rgba(255, 107, 102, 0.16);
}}
QPushButton#flatBtn {{
    background: transparent;
    color: {MUTED};
    border: 1px solid transparent;
    padding: 5px 10px;
    min-height: 16px;
    font-size: 8.5pt;
}}
QPushButton#flatBtn:hover {{
    color: {TEXT};
    background: rgba(255, 255, 255, 0.07);
}}
QTableWidget {{
    background-color: {CARD};
    alternate-background-color: #1d1d20;
    border: 1px solid {HAIRLINE};
    border-radius: 10px;
    gridline-color: #242427;
    selection-background-color: rgba(255, 240, 214, 0.14);
    selection-color: {TEXT};
}}
QHeaderView::section {{
    background-color: {SURFACE};
    color: {MUTED};
    padding: 7px 10px;
    border: none;
    border-bottom: 1px solid {HAIRLINE};
    font-weight: 600;
}}
QProgressBar {{
    background-color: #1a1a1c;
    border: 1px solid {HAIRLINE};
    border-radius: 5px;
    text-align: center;
    height: 10px;
    color: {MUTED};
}}
QProgressBar::chunk {{
    background-color: {ACCENT};
    border-radius: 4px;
}}
QSlider::groove:horizontal {{
    height: 4px;
    background: #2a2a2d;
    border-radius: 2px;
}}
QSlider::sub-page:horizontal {{
    background: {ACCENT};
    border-radius: 2px;
}}
QSlider::handle:horizontal {{
    background: {ACCENT};
    width: 14px;
    height: 14px;
    margin: -5px 0;
    border-radius: 7px;
}}
QListWidget {{
    background-color: #161618;
    border: 1px solid rgba(255, 255, 255, 0.10);
    border-radius: 9px;
    padding: 4px;
    outline: none;
}}
QListWidget::item {{
    padding: 6px 8px;
    border-radius: 6px;
}}
QListWidget::item:selected {{
    background-color: rgba(255, 240, 214, 0.14);
    color: {TEXT};
}}
QScrollArea {{
    background: transparent;
    border: none;
}}
QScrollArea > QWidget > QWidget {{
    background: transparent;
}}
QScrollBar:vertical {{
    background: transparent;
    width: 8px;
    margin: 4px 2px 4px 0px;
}}
QScrollBar::handle:vertical {{
    background: rgba(255, 255, 255, 0.18);
    min-height: 28px;
    border-radius: 3px;
}}
QScrollBar::handle:vertical:hover {{
    background: rgba(255, 255, 255, 0.30);
}}
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical,
QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {{
    background: none;
    height: 0px;
}}
QScrollBar:horizontal {{
    background: transparent;
    height: 8px;
    margin: 2px 4px 0px 4px;
}}
QScrollBar::handle:horizontal {{
    background: rgba(255, 255, 255, 0.18);
    min-width: 28px;
    border-radius: 3px;
}}
QScrollBar::handle:horizontal:hover {{
    background: rgba(255, 255, 255, 0.30);
}}
QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal,
QScrollBar::add-page:horizontal, QScrollBar::sub-page:horizontal {{
    background: none;
    width: 0px;
}}
"""


def _build_palette() -> QPalette:
    """Fusion palette matching the Dark Glass tokens, so standard dialogs stay dark."""
    pal = QPalette()
    bg = QColor(BG)
    surface = QColor(SURFACE)
    card = QColor(CARD)
    raised = QColor(RAISED)
    text = QColor(TEXT)
    muted = QColor(MUTED)
    faint = QColor(FAINT)
    accent = QColor(ACCENT)
    ink = QColor(ACCENT_INK)
    for group in (QPalette.ColorGroup.Active, QPalette.ColorGroup.Inactive):
        pal.setColor(group, QPalette.ColorRole.Window, bg)
        pal.setColor(group, QPalette.ColorRole.WindowText, text)
        pal.setColor(group, QPalette.ColorRole.Base, surface)
        pal.setColor(group, QPalette.ColorRole.AlternateBase, card)
        pal.setColor(group, QPalette.ColorRole.ToolTipBase, raised)
        pal.setColor(group, QPalette.ColorRole.ToolTipText, text)
        pal.setColor(group, QPalette.ColorRole.Text, text)
        pal.setColor(group, QPalette.ColorRole.Button, card)
        pal.setColor(group, QPalette.ColorRole.ButtonText, text)
        pal.setColor(group, QPalette.ColorRole.BrightText, QColor(DANGER))
        pal.setColor(group, QPalette.ColorRole.Link, accent)
        pal.setColor(group, QPalette.ColorRole.LinkVisited, accent)
        pal.setColor(group, QPalette.ColorRole.Highlight, accent)
        pal.setColor(group, QPalette.ColorRole.HighlightedText, ink)
        if hasattr(QPalette.ColorRole, "PlaceholderText"):
            pal.setColor(group, QPalette.ColorRole.PlaceholderText, muted)
    pal.setColor(QPalette.ColorGroup.Disabled, QPalette.ColorRole.Window, bg)
    pal.setColor(QPalette.ColorGroup.Disabled, QPalette.ColorRole.WindowText, faint)
    pal.setColor(QPalette.ColorGroup.Disabled, QPalette.ColorRole.Base, surface)
    pal.setColor(QPalette.ColorGroup.Disabled, QPalette.ColorRole.Text, faint)
    pal.setColor(QPalette.ColorGroup.Disabled, QPalette.ColorRole.Button, surface)
    pal.setColor(QPalette.ColorGroup.Disabled, QPalette.ColorRole.ButtonText, faint)
    return pal


def apply_theme(app: QApplication) -> None:
    app.setStyle("Fusion")
    app.setPalette(_build_palette())
    app.setStyleSheet(DARK_QSS)


def find_repo_root() -> Path:
    """Locate the nxnative-asahi root (repo checkout or AppImage usr/share/nxnative-asahi)."""
    env_root = os.environ.get("NXNATIVE_ROOT")
    if env_root and Path(env_root).is_dir():
        return Path(env_root).resolve()
    here = Path(__file__).resolve()
    for parent in [here.parent, *here.parents]:
        if (parent / "scripts" / "build_asahi_from_nsp.py").is_file() and (parent / "dm" / "games").is_dir():
            return parent
    return here.parent


def config_dir() -> Path:
    base = Path(os.environ.get("XDG_CONFIG_HOME") or (Path.home() / ".config"))
    d = base / "nxnative"
    d.mkdir(parents=True, exist_ok=True)
    return d


def data_dir() -> Path:
    base = Path(os.environ.get("XDG_DATA_HOME") or (Path.home() / ".local" / "share"))
    d = base / "nxnative"
    d.mkdir(parents=True, exist_ok=True)
    return d


def default_settings() -> dict:
    return {
        "fps_mode": "60",          # "60", "30", "uncapped"
        "render_scale": 100,       # 50..100 (%)
        "present_upscale": "off",  # off, nearest, bicubic, fsr1
        "present_sharpness": DEFAULT_PRESENT_SHARPNESS,  # FSR 1 RCAS stops, hundredths (0..200 => 0..2.0)
        "game_upscaler": "game",   # game, linear, fsr1 (NDSR game-upscaler replacement)
        "game_sharpness": DEFAULT_GAME_SHARPNESS,  # DM_UPSCALER_SHARPNESS stops, hundredths (0..200)
        "fullscreen": False,
        "audio_mute": False,
        "hdr": False,
        "network": "off",          # "off", "lan", "online"
        "library_dirs": [],
        "runtime_dir": "",
        "keys_path": "",
        "extra_env": "",
        "per_game": {},
        "last_game": "",
    }


class ConfigStore:
    def __init__(self, path: Optional[Path] = None) -> None:
        self.path = path or (config_dir() / "gui.json")
        self.data = default_settings()
        self.load()

    def load(self) -> None:
        if self.path.is_file():
            try:
                loaded = json.loads(self.path.read_text(encoding="utf-8"))
                if isinstance(loaded, dict):
                    merged = default_settings()
                    merged.update(loaded)
                    self.data = merged
            except Exception:
                self.data = default_settings()

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(json.dumps(self.data, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    def build_launch_env(self, title_id: str = "") -> Dict[str, str]:
        env: Dict[str, str] = {}
        cfg = dict(self.data)
        if title_id and isinstance(self.data.get("per_game"), dict):
            override = self.data["per_game"].get(title_id)
            if isinstance(override, dict):
                cfg.update(override)

        fps_mode = cfg.get("fps_mode", "60")
        if fps_mode == "30":
            env["DM_FPS_TARGET"] = "30"
            env["DM_FPS_HOLD"] = "on"
        elif fps_mode == "uncapped":
            env["DM_FPS_TARGET"] = "60"
            env["DM_FPS_HOLD"] = "off"
        else:
            env["DM_FPS_TARGET"] = "60"
            env["DM_FPS_HOLD"] = "on"

        scale = int(cfg.get("render_scale", 100))
        if 50 <= scale < 100:
            env["DM_RENDER_SCALE"] = f"{scale / 100.0:.2f}"

        upscaler = str(cfg.get("present_upscale", "off"))
        if upscaler not in ("off", "nearest", "bicubic", "fsr1"):
            upscaler = "off"
        if upscaler != "off":
            env["DM_PRESENT_UPSCALE"] = upscaler
        if upscaler == "fsr1":
            try:
                sharpness = int(cfg.get("present_sharpness", DEFAULT_PRESENT_SHARPNESS))
            except (TypeError, ValueError):
                sharpness = DEFAULT_PRESENT_SHARPNESS
            sharpness = max(0, min(200, sharpness))
            env["DM_PRESENT_SHARPNESS"] = f"{sharpness / 100.0:.2f}"

        game_upscaler = str(cfg.get("game_upscaler", "game"))
        if game_upscaler not in ("game", "linear", "fsr1"):
            game_upscaler = "game"
        if game_upscaler != "game":
            env["DM_UPSCALER"] = game_upscaler
        if game_upscaler == "fsr1":
            try:
                game_sharpness = int(cfg.get("game_sharpness", DEFAULT_GAME_SHARPNESS))
            except (TypeError, ValueError):
                game_sharpness = DEFAULT_GAME_SHARPNESS
            game_sharpness = max(0, min(200, game_sharpness))
            env["DM_UPSCALER_SHARPNESS"] = f"{game_sharpness / 100.0:.2f}"

        if cfg.get("fullscreen"):
            env["DM_FULLSCREEN"] = "1"
        if cfg.get("audio_mute"):
            env["DM_AUDIO_MUTE"] = "1"
        if cfg.get("hdr"):
            env["DM_HDR"] = "on"
        net = cfg.get("network", "off")
        if net in ("lan", "online"):
            env["DM_NETWORK"] = net

        extra = str(cfg.get("extra_env", "")).strip()
        if extra:
            for token in shlex.split(extra):
                if "=" in token:
                    k, v = token.split("=", 1)
                    if k:
                        env[k] = v
        return env


@dataclass
class GameEntry:
    title_id: str
    name: str
    status: str                  # "Ready", "Needs Host", "Needs Shaders", "Profile Only"
    build_dir: Optional[Path] = None
    run_script: Optional[Path] = None
    runtime_bin: Optional[Path] = None
    save_dir: Optional[Path] = None
    version: str = ""
    render_base: str = ""
    notes: str = ""
    icon_path: Optional[Path] = None


def load_profiles(repo_root: Path) -> Dict[str, Dict[str, str]]:
    profiles: Dict[str, Dict[str, str]] = {}
    games_dir = repo_root / "dm" / "games"
    if not games_dir.is_dir():
        return profiles
    for child in sorted(games_dir.iterdir()):
        tsv = child / "game.tsv"
        if not tsv.is_file():
            continue
        meta: Dict[str, str] = {"title_id": child.name, "name": child.name}
        try:
            for line in tsv.read_text(encoding="utf-8", errors="replace").splitlines():
                s = line.strip()
                if not s or s.startswith("#") or "\t" not in s:
                    continue
                k, v = s.split("\t", 1)
                if k in ("name", "title_id", "render_base", "fps_target", "package"):
                    meta[k] = v.strip()
        except OSError:
            pass
        profiles[child.name.upper()] = meta
    return profiles


def _find_icon(build_dir: Path) -> Optional[Path]:
    """The game's extracted 256x256 key art (icon.jpg), else icon.png, if present."""
    for name in ("icon.jpg", "icon.png"):
        p = build_dir / name
        if p.is_file():
            return p
    found = []
    for ext in ("jpg", "png"):
        found.extend(build_dir.glob(f"extract/*/icon.{ext}"))
        found.extend(build_dir.glob(f"extract/*/*/icon.{ext}"))
    if found:
        try:
            return max(found, key=lambda p: p.stat().st_mtime)
        except OSError:
            return found[-1]
    return None


def _scan_build_dir(build_dir: Path, profiles: Dict[str, Dict[str, str]]) -> Optional[GameEntry]:
    m = re.match(r"^([0-9A-Fa-f]{16})_build$", build_dir.name)
    if not m:
        return None
    tid = m.group(1).upper()
    meta = profiles.get(tid, {})
    name = meta.get("name", build_dir.parent.name.replace("_", " "))
    run_sh = build_dir / "run.sh"
    host_bin = build_dir / "host-asahi" / "nxnative-asahi"
    shader_cache = build_dir / "shader" / "cache"
    has_shaders = shader_cache.is_dir() and any(shader_cache.glob("*.img"))
    patched_dirs = sorted(p for p in build_dir.glob("patched_*") if p.is_dir())
    version = patched_dirs[-1].name.replace("patched_", "") if patched_dirs else ""
    save_dir = build_dir / "run" / "save"

    if run_sh.is_file() and host_bin.is_file() and has_shaders:
        status = "Ready"
    elif not host_bin.is_file():
        status = "Needs Host"
    elif not has_shaders:
        status = "Needs Shaders"
    else:
        status = "Ready"

    return GameEntry(
        title_id=tid,
        name=name,
        status=status,
        build_dir=build_dir,
        run_script=run_sh if run_sh.is_file() else None,
        runtime_bin=host_bin if host_bin.is_file() else None,
        save_dir=save_dir if save_dir.is_dir() else None,
        version=version,
        render_base=meta.get("render_base", ""),
        notes=str(build_dir),
        icon_path=_find_icon(build_dir),
    )


def discover_games(repo_root: Path, extra_dirs: List[str]) -> List[GameEntry]:
    profiles = load_profiles(repo_root)
    search_roots: List[Path] = []
    env_games = os.environ.get("NXNATIVE_GAMES_DIR")
    if env_games:
        search_roots.append(Path(env_games))
    for d in extra_dirs:
        if d:
            search_roots.append(Path(d))
    search_roots.extend([
        repo_root / "games",
        data_dir() / "games",
        Path.home() / "Games" / "nxnative",
    ])

    found: Dict[str, GameEntry] = {}
    seen_dirs = set()
    for root in search_roots:
        if not root.is_dir():
            continue
        r = root.resolve()
        if r in seen_dirs:
            continue
        seen_dirs.add(r)
        candidates = [r]
        try:
            for c1 in r.iterdir():
                if c1.is_dir():
                    candidates.append(c1)
                    if not c1.name.endswith("_build"):
                        for c2 in c1.iterdir():
                            if c2.is_dir() and c2.name.endswith("_build"):
                                candidates.append(c2)
        except OSError:
            continue
        for cand in candidates:
            entry = _scan_build_dir(cand, profiles)
            if entry and entry.title_id not in found:
                found[entry.title_id] = entry

    entries = sorted(found.values(), key=lambda g: (g.status != "Ready", g.name.lower()))
    for tid, meta in sorted(profiles.items(), key=lambda kv: kv[1].get("name", kv[0]).lower()):
        if tid not in found:
            entries.append(
                GameEntry(
                    title_id=tid,
                    name=meta.get("name", tid),
                    status="Profile Only",
                    render_base=meta.get("render_base", ""),
                    notes="Supported profile — use Builds to prepare your NSP/NUP.",
                )
            )
    return entries


def build_compile_command(
    repo_root: Path,
    source: str,
    keys: str = "",
    work_dir: str = "",
    title_id: str = "",
    jobs: int = 0,
    skip_shaders: bool = False,
    skip_host: bool = False,
) -> List[str]:
    script = str(repo_root / "scripts" / "build_asahi_from_nsp.py")
    cmd = [sys.executable, "-u", script, source]
    if keys:
        cmd.extend(["-k", keys])
    if work_dir:
        cmd.extend(["--work-dir", work_dir])
    if title_id:
        cmd.extend(["--title-id", title_id])
    if jobs > 0:
        cmd.extend(["--jobs", str(jobs)])
    if skip_shaders:
        cmd.append("--skip-shaders")
    if skip_host:
        cmd.append("--skip-host")
    return cmd


def format_scale_label(scale_pct: int, render_base: str) -> str:
    m = re.match(r"(\d+)x(\d+)", render_base.strip())
    if m:
        bw, bh = int(m.group(1)), int(m.group(2))
        sw = max(1, int(round(bw * scale_pct / 100.0)))
        sh = max(1, int(round(bh * scale_pct / 100.0)))
        return f"{scale_pct}% ({sw}×{sh})"
    return f"{scale_pct}%"


# Present-path spatial upscalers exposed by the Linux Honeykrisp host
# (DM_PRESENT_UPSCALE, DM_PRESENT_SHARPNESS). Temporal/tensor upscalers such as
# DLSS, XeSS, FSR 3.1 and MetalFX need motion/depth inputs or Apple/other GPU
# blocks that Honeykrisp does not provide in the desktop present path.
PRESENT_UPSCALERS = [
    ("off", "Standard (bilinear)"),
    ("nearest", "Nearest neighbor"),
    ("bicubic", "Bicubic (Catmull-Rom)"),
    ("fsr1", "AMD FidelityFX FSR 1 (EASU + RCAS)"),
]
DEFAULT_PRESENT_SHARPNESS = 25   # hundredths of a stop: 0.25 = AMD's default
# The game's own NDSR tensor-network upscaler (Switch 2 titles whose profile
# names its compute shaders) can be replaced at its compute dispatch on
# Honeykrisp by a plain scale: linear bilinear or AMD FSR 1 (EASU + RCAS).
GAME_UPSCALERS = [
    ("game", "Game's own"),
    ("linear", "Linear (bilinear)"),
    ("fsr1", "AMD FidelityFX FSR 1 (EASU + RCAS)"),
]
DEFAULT_GAME_SHARPNESS = 25      # hundredths of a stop: 0.25 = AMD's default
UPSCALE_TOOLTIP = (
    "Scales the finished game picture to the window when it is smaller than the screen. "
    "Bicubic and FSR 1 run on Honeykrisp's VkFragmentShader/VkSampler pipeline in the present pass."
)
GAME_UPSCALE_TOOLTIP = (
    "Replaces a game's own NDSR tensor-network upscaler (used by some Switch 2 titles) "
    "with a Honeykrisp compute scale inside the frame. Linear is a bilinear scale; "
    "FSR 1 adds edge-adaptive EASU upscaling and RCAS sharpening. Games whose profile "
    "names no NDSR shader keep their own frame path."
)


def format_sharpness_label(value: int) -> str:
    stops = max(0, min(200, int(value))) / 100.0
    if value == 0:
        return "0.00 (maximum sharpening)"
    if abs(value - DEFAULT_PRESENT_SHARPNESS) <= 1:
        return f"{stops:.2f} stops (default)"
    if stops < 0.625:
        return f"{stops:.2f} stops (soft)"
    if stops < 1.25:
        return f"{stops:.2f} stop (softer)"
    return f"{stops:.2f} stops (very soft)"


def _status_color(status: str) -> str:
    if status == "Ready":
        return GREEN
    if status == "Profile Only":
        return FAINT
    return AMBER


# ---- Custom-painted widgets (NX2Apple hero and cover rail) ----

class CoverArt(QWidget):
    """Rounded 16:9 key-art tile: blurred fill with the sharp icon fitted on top."""

    def __init__(self, icon_path: Optional[Path], name: str, parent: Optional[QWidget] = None) -> None:
        super().__init__(parent)
        self.setFixedSize(224, 126)
        self.setAttribute(Qt.WidgetAttribute.WA_TransparentForMouseEvents, True)
        self.selected = False
        self.hovered = False
        self._name = name
        self._pixmap = QPixmap(str(icon_path)) if icon_path and Path(icon_path).is_file() else QPixmap()
        self.setCursor(Qt.CursorShape.PointingHandCursor)

    def set_selected(self, selected: bool) -> None:
        if self.selected != selected:
            self.selected = selected
            self.update()

    def paintEvent(self, _event) -> None:
        p = QPainter(self)
        p.setRenderHint(QPainter.RenderHint.Antialiasing, True)
        p.setRenderHint(QPainter.RenderHint.SmoothPixmapTransform, True)
        r = QRectF(self.rect()).adjusted(1, 1, -1, -1)
        path = QPainterPath()
        path.addRoundedRect(r, 12, 12)
        p.save()
        p.setClipPath(path)
        if not self._pixmap.isNull():
            # blurred cover fill
            small = self._pixmap.scaled(32, 32, Qt.AspectRatioMode.KeepAspectRatioByExpanding,
                                        Qt.TransformationMode.SmoothTransformation)
            blurred = small.scaled(self.width(), self.height(), Qt.AspectRatioMode.KeepAspectRatioByExpanding,
                                   Qt.TransformationMode.SmoothTransformation)
            bx = (self.width() - blurred.width()) // 2
            by = (self.height() - blurred.height()) // 2
            p.setOpacity(0.75)
            p.drawPixmap(bx, by, blurred)
            p.setOpacity(1.0)
            # sharp, aspect-fitted icon
            sharp = self._pixmap.scaled(self.height(), self.height(), Qt.AspectRatioMode.KeepAspectRatio,
                                        Qt.TransformationMode.SmoothTransformation)
            sx = (self.width() - sharp.width()) // 2
            p.drawPixmap(sx, 0, sharp)
        else:
            g = QLinearGradient(0, 0, self.width(), self.height())
            g.setColorAt(0, QColor("#23242a"))
            g.setColorAt(1, QColor("#141416"))
            p.fillRect(self.rect(), g)
            p.setPen(QColor(255, 240, 214, 120))
            f = QFont(self.font())
            f.setPointSize(26)
            f.setBold(True)
            p.setFont(f)
            initial = (self._name.strip()[:1] or "?").upper()
            p.drawText(self.rect(), Qt.AlignmentFlag.AlignCenter, initial)
        # bottom vignette for legibility
        vg = QLinearGradient(0, self.height() * 0.55, 0, self.height())
        vg.setColorAt(0, QColor(0, 0, 0, 0))
        vg.setColorAt(1, QColor(0, 0, 0, 120))
        p.fillRect(self.rect(), vg)
        p.restore()

        if self.selected:
            pen = QPen(QColor(ACCENT), 2.4)
        elif self.hovered:
            pen = QPen(QColor(255, 255, 255, 90), 1.6)
        else:
            pen = QPen(QColor(255, 255, 255, 22), 1.0)
        p.setPen(pen)
        p.setBrush(Qt.BrushStyle.NoBrush)
        p.drawPath(path)


class CoverCard(QFrame):
    """A cover in the library rail (NX2Apple "Recently played" card)."""

    clicked = Signal(str)
    activated = Signal(str)

    def __init__(self, game: GameEntry, parent: Optional[QWidget] = None) -> None:
        super().__init__(parent)
        self.game = game
        self.setObjectName("coverCard")
        self.setFixedWidth(224)
        self.setCursor(Qt.CursorShape.PointingHandCursor)
        self.setStyleSheet("QFrame#coverCard { background: transparent; border: none; }")
        v = QVBoxLayout(self)
        v.setContentsMargins(0, 0, 0, 0)
        v.setSpacing(4)

        self.art = CoverArt(game.icon_path, game.name, self)
        v.addWidget(self.art)

        fm = QFontMetrics(QFont(self.font().family(), 10))
        self.title_lbl = QLabel(fm.elidedText(game.name, Qt.TextElideMode.ElideRight, 220), self)
        self.title_lbl.setObjectName("coverTitle")
        self.title_lbl.setAttribute(Qt.WidgetAttribute.WA_TransparentForMouseEvents, True)
        v.addWidget(self.title_lbl)

        sub = game.status
        if game.version:
            sub += f" · {game.version}"
        self.meta_lbl = QLabel(sub, self)
        self.meta_lbl.setObjectName("coverMeta")
        self.meta_lbl.setStyleSheet(f"color: {_status_color(game.status)}; font-size: 8.5pt;")
        self.meta_lbl.setAttribute(Qt.WidgetAttribute.WA_TransparentForMouseEvents, True)
        v.addWidget(self.meta_lbl)

    def set_selected(self, selected: bool) -> None:
        self.art.set_selected(selected)
        self.title_lbl.setStyleSheet(
            f"color: {TEXT if selected else 'rgba(245, 245, 247, 0.82)'}; "
            f"font-size: 9.5pt; font-weight: {700 if selected else 600}; padding-top: 2px;"
        )

    def enterEvent(self, event) -> None:
        self.art.hovered = True
        self.art.update()
        super().enterEvent(event)

    def leaveEvent(self, event) -> None:
        self.art.hovered = False
        self.art.update()
        super().leaveEvent(event)

    def mouseReleaseEvent(self, event) -> None:
        if event.button() == Qt.MouseButton.LeftButton:
            self.clicked.emit(self.game.title_id)
        super().mouseReleaseEvent(event)

    def mouseDoubleClickEvent(self, event) -> None:
        if event.button() == Qt.MouseButton.LeftButton:
            self.activated.emit(self.game.title_id)
        super().mouseDoubleClickEvent(event)


class HeroPanel(QFrame):
    """Full-bleed selected-game hero: blurred key art backdrop, title and Play pill."""

    def __init__(self, parent: Optional[QWidget] = None) -> None:
        super().__init__(parent)
        self.setMinimumHeight(300)
        self._pixmap = QPixmap()

        v = QVBoxLayout(self)
        v.setContentsMargins(40, 30, 40, 30)
        v.setSpacing(8)
        v.addStretch(1)

        self.title_lbl = QLabel("", self)
        self.title_lbl.setObjectName("heroTitle")
        self.title_lbl.setWordWrap(True)
        v.addWidget(self.title_lbl)

        self.meta_lbl = QLabel("", self)
        self.meta_lbl.setObjectName("heroMeta")
        v.addWidget(self.meta_lbl)
        v.addSpacing(6)

        row = QHBoxLayout()
        row.setSpacing(10)
        self.play_btn = QPushButton("▶  Play", self)
        self.play_btn.setObjectName("heroPlay")
        row.addWidget(self.play_btn)

        self.stop_btn = QPushButton("Stop", self)
        self.stop_btn.setObjectName("dangerBtn")
        self.stop_btn.setVisible(False)
        row.addWidget(self.stop_btn)

        self.more_btn = QPushButton("⋯", self)
        self.more_btn.setObjectName("heroMore")
        self.more_btn.setToolTip("More options")
        row.addWidget(self.more_btn)
        row.addStretch(1)
        v.addLayout(row)

    def set_game(self, game: Optional[GameEntry], subtitle: str = "") -> None:
        if game is None:
            self.title_lbl.setText("Your library is empty")
            self.meta_lbl.setText(subtitle or "Prepare a Switch game in Builds to get started.")
            self._pixmap = QPixmap()
        else:
            self.title_lbl.setText(game.name)
            parts = [game.status]
            if game.version:
                parts.append(game.version)
            if game.render_base:
                parts.append(f"Base {game.render_base}")
            parts.append(game.title_id)
            self.meta_lbl.setText("   •   ".join(parts))
            self._pixmap = QPixmap(str(game.icon_path)) if game.icon_path and Path(game.icon_path).is_file() else QPixmap()
        self.update()

    def paintEvent(self, _event) -> None:
        p = QPainter(self)
        p.setRenderHint(QPainter.RenderHint.Antialiasing, True)
        p.setRenderHint(QPainter.RenderHint.SmoothPixmapTransform, True)
        r = self.rect()
        p.fillRect(r, QColor(BG))

        if not self._pixmap.isNull():
            # full-bleed, intentionally soft backdrop from the 256px icon
            small = self._pixmap.scaled(40, 40, Qt.AspectRatioMode.KeepAspectRatioByExpanding,
                                        Qt.TransformationMode.SmoothTransformation)
            bg = small.scaled(r.width(), r.height(), Qt.AspectRatioMode.KeepAspectRatioByExpanding,
                              Qt.TransformationMode.SmoothTransformation)
            bx = (r.width() - bg.width()) // 2
            by = (r.height() - bg.height()) // 2
            p.setOpacity(0.9)
            p.drawPixmap(bx, by, bg)
            p.setOpacity(1.0)

            hg = QLinearGradient(0, 0, r.width(), 0)
            hg.setColorAt(0.0, QColor(14, 14, 15, 242))
            hg.setColorAt(0.45, QColor(14, 14, 15, 175))
            hg.setColorAt(1.0, QColor(14, 14, 15, 120))
            p.fillRect(r, hg)
            vg = QLinearGradient(0, r.height() * 0.30, 0, r.height())
            vg.setColorAt(0.0, QColor(14, 14, 15, 0))
            vg.setColorAt(1.0, QColor(14, 14, 15, 255))
            p.fillRect(r, vg)

            # sharp square cover on the right on wide windows
            if r.width() >= 860 and r.height() >= 260:
                size = min(248, r.height() - 78)
                x = r.width() - size - 52
                y = (r.height() - size) // 2
                box = QRectF(x, y, size, size)
                path = QPainterPath()
                path.addRoundedRect(box, 18, 18)
                p.save()
                p.setClipPath(path)
                sharp = self._pixmap.scaled(size, size, Qt.AspectRatioMode.KeepAspectRatioByExpanding,
                                            Qt.TransformationMode.SmoothTransformation)
                p.drawPixmap(int(x), int(y), sharp)
                p.restore()
                p.setPen(QPen(QColor(255, 255, 255, 40), 1.0))
                p.setBrush(Qt.BrushStyle.NoBrush)
                p.drawPath(path)
        else:
            g = QLinearGradient(0, 0, r.width(), r.height())
            g.setColorAt(0.0, QColor("#1b1d24"))
            g.setColorAt(0.6, QColor("#121317"))
            g.setColorAt(1.0, QColor("#0e0e0f"))
            p.fillRect(r, g)
            glow = QRadialGradient(QPointF(r.width() * 0.78, r.height() * 0.35), max(r.width(), r.height()) * 0.6)
            glow.setColorAt(0.0, QColor(255, 240, 214, 26))
            glow.setColorAt(1.0, QColor(255, 240, 214, 0))
            p.fillRect(r, glow)
            vg = QLinearGradient(0, r.height() * 0.4, 0, r.height())
            vg.setColorAt(0.0, QColor(14, 14, 15, 0))
            vg.setColorAt(1.0, QColor(14, 14, 15, 255))
            p.fillRect(r, vg)

        # hairline at the bottom to separate hero from the rail
        p.setPen(QPen(QColor(255, 255, 255, 16), 1.0))
        p.drawLine(0, r.height() - 1, r.width(), r.height() - 1)


class GameSettingsDialog(QDialog):
    """Per-game launch options and profile override editor."""

    def __init__(self, game: GameEntry, cfg: ConfigStore, parent: Optional[QWidget] = None) -> None:
        super().__init__(parent)
        self.game = game
        self.cfg = cfg
        self.setWindowTitle(f"Options — {game.name}")
        self.resize(640, 740)

        per_game = cfg.data.get("per_game", {})
        existing = per_game.get(game.title_id) if isinstance(per_game, dict) else None
        has_custom = isinstance(existing, dict) and bool(existing)
        initial = dict(cfg.data)
        if has_custom:
            initial.update(existing)

        vbox = QVBoxLayout(self)
        vbox.setContentsMargins(22, 20, 22, 18)
        vbox.setSpacing(10)

        info = QLabel(
            f"<span style='font-size:14pt; font-weight:800;'>{game.name}</span><br>"
            f"<span style='color:{MUTED};'>{game.title_id}   •   {game.status}"
            + (f"   •   Base 3D {game.render_base}" if game.render_base else "")
            + (f"   •   Build {game.version}" if game.version else "")
            + "</span>"
        )
        vbox.addWidget(info)

        presets = QHBoxLayout()
        presets.setSpacing(6)
        p_bal = QPushButton("60 FPS Balanced (85%)")
        p_bal.setObjectName("chip")
        p_bal.clicked.connect(lambda: self._apply_preset("uncapped", 85))
        p_qual = QPushButton("Max Quality (100%)")
        p_qual.setObjectName("chip")
        p_qual.clicked.connect(lambda: self._apply_preset("60", 100))
        p_bat = QPushButton("30 FPS Battery")
        p_bat.setObjectName("chip")
        p_bat.clicked.connect(lambda: self._apply_preset("30", 100))
        for b in (p_bal, p_qual, p_bat):
            presets.addWidget(b)
        presets.addStretch()
        vbox.addLayout(presets)

        self.use_custom = QCheckBox("Use custom options for this game (overrides global settings)")
        self.use_custom.setChecked(has_custom)
        self.use_custom.toggled.connect(self._on_toggle_custom)
        vbox.addWidget(self.use_custom)

        self.form_box = QFrame()
        self.form_box.setObjectName("card")
        form = QFormLayout(self.form_box)
        form.setContentsMargins(16, 14, 16, 14)
        form.setSpacing(10)

        self.fps_combo = QComboBox()
        self.fps_combo.addItem("60 FPS (default)", "60")
        self.fps_combo.addItem("30 FPS (power saver)", "30")
        self.fps_combo.addItem("Uncapped (DM_FPS_HOLD=off)", "uncapped")
        idx = self.fps_combo.findData(initial.get("fps_mode", "60"))
        self.fps_combo.setCurrentIndex(idx if idx >= 0 else 0)
        self.fps_combo.currentIndexChanged.connect(self._update_preview)
        form.addRow("Frame rate", self.fps_combo)

        scale_row = QHBoxLayout()
        self.scale_slider = QSlider(Qt.Orientation.Horizontal)
        self.scale_slider.setRange(50, 100)
        self.scale_slider.setSingleStep(5)
        self.scale_slider.setValue(int(initial.get("render_scale", 100)))
        self.scale_lbl = QLabel(format_scale_label(self.scale_slider.value(), game.render_base))
        self.scale_slider.valueChanged.connect(self._on_scale_changed)
        scale_row.addWidget(self.scale_slider, 1)
        scale_row.addWidget(self.scale_lbl)
        form.addRow("Render scale", scale_row)

        self.upscaler_combo = QComboBox()
        for value, label in PRESENT_UPSCALERS:
            self.upscaler_combo.addItem(label, value)
        self.upscaler_combo.setToolTip(UPSCALE_TOOLTIP)
        uidx = self.upscaler_combo.findData(initial.get("present_upscale", "off"))
        self.upscaler_combo.setCurrentIndex(uidx if uidx >= 0 else 0)
        form.addRow("Present upscaler", self.upscaler_combo)

        self._sharpness_row = QHBoxLayout()
        self.sharpness_slider = QSlider(Qt.Orientation.Horizontal)
        self.sharpness_slider.setRange(0, 200)
        self.sharpness_slider.setSingleStep(5)
        self.sharpness_slider.setTickInterval(25)
        try:
            initial_sharpness = int(initial.get("present_sharpness", DEFAULT_PRESENT_SHARPNESS))
        except (TypeError, ValueError):
            initial_sharpness = DEFAULT_PRESENT_SHARPNESS
        self.sharpness_slider.setValue(max(0, min(200, initial_sharpness)))
        self.sharpness_slider.setToolTip(
            "FSR 1 RCAS sharpening in stops: 0 is strongest, 0.25 is AMD's default; larger values soften sharpening."
        )
        self.sharpness_lbl = QLabel(format_sharpness_label(self.sharpness_slider.value()))
        self.sharpness_slider.valueChanged.connect(self._on_sharpness_changed)
        self._sharpness_row.addWidget(self.sharpness_slider, 1)
        self._sharpness_row.addWidget(self.sharpness_lbl)
        form.addRow("FSR 1 sharpness", self._sharpness_row)
        self.upscaler_combo.currentIndexChanged.connect(self._on_upscaler_changed)

        self.game_upscaler_combo = QComboBox()
        for value, label in GAME_UPSCALERS:
            self.game_upscaler_combo.addItem(label, value)
        self.game_upscaler_combo.setToolTip(GAME_UPSCALE_TOOLTIP)
        guidx = self.game_upscaler_combo.findData(initial.get("game_upscaler", "game"))
        self.game_upscaler_combo.setCurrentIndex(guidx if guidx >= 0 else 0)
        form.addRow("Game's upscaler", self.game_upscaler_combo)

        self._game_sharpness_row = QHBoxLayout()
        self.game_sharpness_slider = QSlider(Qt.Orientation.Horizontal)
        self.game_sharpness_slider.setRange(0, 200)
        self.game_sharpness_slider.setSingleStep(5)
        self.game_sharpness_slider.setTickInterval(25)
        try:
            initial_game_sharpness = int(initial.get("game_sharpness", DEFAULT_GAME_SHARPNESS))
        except (TypeError, ValueError):
            initial_game_sharpness = DEFAULT_GAME_SHARPNESS
        self.game_sharpness_slider.setValue(max(0, min(200, initial_game_sharpness)))
        self.game_sharpness_slider.setToolTip(
            "Game FSR 1 RCAS sharpening in stops: 0 is strongest, 0.25 is AMD's default; larger values soften sharpening."
        )
        self.game_sharpness_lbl = QLabel(format_sharpness_label(self.game_sharpness_slider.value()))
        self.game_sharpness_slider.valueChanged.connect(self._on_game_sharpness_changed)
        self._game_sharpness_row.addWidget(self.game_sharpness_slider, 1)
        self._game_sharpness_row.addWidget(self.game_sharpness_lbl)
        form.addRow("Game FSR 1 sharpness", self._game_sharpness_row)
        self.game_upscaler_combo.currentIndexChanged.connect(self._on_game_upscaler_changed)

        self.fullscreen_cb = QCheckBox("Start in fullscreen (DM_FULLSCREEN=1)")
        self.fullscreen_cb.setChecked(bool(initial.get("fullscreen", False)))
        self.fullscreen_cb.toggled.connect(self._update_preview)
        form.addRow("", self.fullscreen_cb)

        self.hdr_cb = QCheckBox("HDR PQ output (DM_HDR=on)")
        self.hdr_cb.setChecked(bool(initial.get("hdr", False)))
        self.hdr_cb.toggled.connect(self._update_preview)
        form.addRow("", self.hdr_cb)

        self.mute_cb = QCheckBox("Mute audio (DM_AUDIO_MUTE=1)")
        self.mute_cb.setChecked(bool(initial.get("audio_mute", False)))
        self.mute_cb.toggled.connect(self._update_preview)
        form.addRow("", self.mute_cb)

        self.net_combo = QComboBox()
        self.net_combo.addItems(["off", "lan", "online"])
        nidx = self.net_combo.findText(initial.get("network", "off"))
        self.net_combo.setCurrentIndex(nidx if nidx >= 0 else 0)
        self.net_combo.currentIndexChanged.connect(self._update_preview)
        form.addRow("Network", self.net_combo)

        self.extra_env = QLineEdit(str(initial.get("extra_env", "")))
        self.extra_env.setPlaceholderText("e.g. NX_VK_PROF=1 DM_LAN_PEERS=192.168.1.50")
        self.extra_env.textChanged.connect(self._update_preview)
        form.addRow("Extra env", self.extra_env)
        vbox.addWidget(self.form_box)

        self.env_preview = QLabel("")
        self.env_preview.setWordWrap(True)
        self.env_preview.setObjectName("mono")
        vbox.addWidget(self.env_preview)

        btns = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Save | QDialogButtonBox.StandardButton.Cancel
        )
        btns.accepted.connect(self._save_and_accept)
        btns.rejected.connect(self.reject)
        vbox.addWidget(btns)

        self._sync_upscaler_controls()
        self._on_toggle_custom(has_custom)
        self._update_preview()

    def _on_toggle_custom(self, enabled: bool) -> None:
        self.form_box.setEnabled(enabled)
        self._update_preview()

    def _on_scale_changed(self, value: int) -> None:
        self.scale_lbl.setText(format_scale_label(value, self.game.render_base))
        self._update_preview()

    def _sync_upscaler_controls(self) -> None:
        fsr = self.upscaler_combo.currentData() == "fsr1"
        self.sharpness_slider.setEnabled(fsr)
        if hasattr(self, "_sharpness_row"):
            self._sharpness_row.setEnabled(fsr)
        gfsr = self.game_upscaler_combo.currentData() == "fsr1"
        self.game_sharpness_slider.setEnabled(gfsr)
        if hasattr(self, "_game_sharpness_row"):
            self._game_sharpness_row.setEnabled(gfsr)

    def _on_upscaler_changed(self, _index: int = 0) -> None:
        self._sync_upscaler_controls()
        self._update_preview()

    def _on_sharpness_changed(self, value: int) -> None:
        self.sharpness_lbl.setText(format_sharpness_label(value))
        self._update_preview()

    def _on_game_upscaler_changed(self, _index: int = 0) -> None:
        self._sync_upscaler_controls()
        self._update_preview()

    def _on_game_sharpness_changed(self, value: int) -> None:
        self.game_sharpness_lbl.setText(format_sharpness_label(value))
        self._update_preview()

    def _apply_preset(self, fps_mode: str, scale: int) -> None:
        self.use_custom.setChecked(True)
        idx = self.fps_combo.findData(fps_mode)
        if idx >= 0:
            self.fps_combo.setCurrentIndex(idx)
        self.scale_slider.setValue(scale)
        self._update_preview()

    def current_override(self) -> Optional[dict]:
        if not self.use_custom.isChecked():
            return None
        return {
            "fps_mode": self.fps_combo.currentData(),
            "render_scale": self.scale_slider.value(),
            "present_upscale": self.upscaler_combo.currentData(),
            "present_sharpness": self.sharpness_slider.value(),
            "game_upscaler": self.game_upscaler_combo.currentData(),
            "game_sharpness": self.game_sharpness_slider.value(),
            "fullscreen": self.fullscreen_cb.isChecked(),
            "hdr": self.hdr_cb.isChecked(),
            "audio_mute": self.mute_cb.isChecked(),
            "network": self.net_combo.currentText(),
            "extra_env": self.extra_env.text().strip(),
        }

    def _update_preview(self) -> None:
        tmp = ConfigStore.__new__(ConfigStore)
        tmp.data = dict(self.cfg.data)
        tmp.data["per_game"] = dict(self.cfg.data.get("per_game", {}))
        ov = self.current_override()
        if ov is None:
            tmp.data["per_game"].pop(self.game.title_id, None)
        else:
            tmp.data["per_game"][self.game.title_id] = ov
        env = tmp.build_launch_env(self.game.title_id)
        pairs = " ".join(f"{k}={v}" for k, v in sorted(env.items()))
        self.env_preview.setText(f"Launch env: {pairs}" if pairs else "Launch env: (defaults)")

    def _save_and_accept(self) -> None:
        per_game = self.cfg.data.setdefault("per_game", {})
        ov = self.current_override()
        if ov is None:
            per_game.pop(self.game.title_id, None)
        else:
            per_game[self.game.title_id] = ov
        self.cfg.save()
        self.accept()


class MainWindow(QMainWindow):
    def __init__(self, repo_root: Path, cfg: ConfigStore) -> None:
        super().__init__()
        self.repo_root = repo_root
        self.cfg = cfg
        self.games: List[GameEntry] = []
        self._visible_games: List[GameEntry] = []
        self.cover_cards: Dict[str, CoverCard] = {}
        self.selected_game: Optional[GameEntry] = None
        self.game_proc: Optional[QProcess] = None
        self.compile_proc: Optional[QProcess] = None

        self.setWindowTitle(f"{APP_NAME} — Asahi Linux")
        self.resize(1320, 860)

        self._build_ui()
        self.refresh_library()
        self.refresh_saves_and_users()

    # ---- Chrome ----
    def _build_ui(self) -> None:
        root = QWidget()
        root.setObjectName("root")
        self.setCentralWidget(root)
        outer = QVBoxLayout(root)
        outer.setContentsMargins(0, 0, 0, 0)
        outer.setSpacing(0)

        outer.addWidget(self._build_top_bar())

        self.stack = QStackedWidget()
        self.stack.addWidget(self._build_library_page())
        self.stack.addWidget(self._build_builds_page())
        self.stack.addWidget(self._build_settings_page())
        self.stack.addWidget(self._build_saves_users_page())
        outer.addWidget(self.stack, 1)

        outer.addWidget(self._build_activity_bar())

    def _build_top_bar(self) -> QFrame:
        bar = QFrame()
        bar.setObjectName("topBar")
        bar.setFixedHeight(64)
        h = QHBoxLayout(bar)
        h.setContentsMargins(24, 0, 24, 0)
        h.setSpacing(12)

        brand = QHBoxLayout()
        brand.setSpacing(8)
        title = QLabel("nxnative")
        title.setObjectName("brandTitle")
        badge = QLabel("asahi")
        badge.setObjectName("brandBadge")
        brand.addWidget(title, 0, Qt.AlignmentFlag.AlignVCenter)
        brand.addWidget(badge, 0, Qt.AlignmentFlag.AlignVCenter)
        h.addLayout(brand)

        h.addStretch(1)

        pill = QFrame()
        pill.setObjectName("navPill")
        pill.setFixedHeight(42)
        pl = QHBoxLayout(pill)
        pl.setContentsMargins(4, 4, 4, 4)
        pl.setSpacing(2)
        self.nav_buttons: List[QPushButton] = []
        for idx, label in enumerate(("Library", "Builds", "Settings", "Saves")):
            b = QPushButton(label)
            b.setObjectName("navTab")
            b.setCheckable(True)
            b.setAutoExclusive(True)
            b.setCursor(Qt.CursorShape.PointingHandCursor)
            b.clicked.connect(lambda _=False, i=idx: self._on_nav(i))
            pl.addWidget(b)
            self.nav_buttons.append(b)
        self.nav_buttons[0].setChecked(True)
        h.addWidget(pill, 0, Qt.AlignmentFlag.AlignVCenter)

        h.addStretch(1)

        self.search_box = QLineEdit()
        self.search_box.setObjectName("search")
        self.search_box.setPlaceholderText("Search library")
        self.search_box.setFixedSize(190, 34)
        self.search_box.textChanged.connect(self._apply_library_filter)
        h.addWidget(self.search_box, 0, Qt.AlignmentFlag.AlignVCenter)
        return bar

    def _build_activity_bar(self) -> QFrame:
        bar = QFrame()
        bar.setObjectName("activityBar")
        bar.setFixedHeight(36)
        h = QHBoxLayout(bar)
        h.setContentsMargins(24, 0, 20, 0)
        h.setSpacing(10)

        dot = QLabel("●")
        dot.setStyleSheet(f"color: {GREEN}; font-size: 8pt;")
        h.addWidget(dot)
        left = QLabel("Local library")
        left.setObjectName("muted")
        h.addWidget(left)
        h.addWidget(QLabel("·"))
        self.status_badge = QLabel("")
        self.status_badge.setObjectName("faint")
        h.addWidget(self.status_badge)
        h.addStretch(1)

        self.log_toggle = QPushButton("Game log")
        self.log_toggle.setObjectName("flatBtn")
        self.log_toggle.setCheckable(True)
        self.log_toggle.toggled.connect(self._set_log_visible)
        h.addWidget(self.log_toggle)

        self.folder_btn = QPushButton("Open folder")
        self.folder_btn.setObjectName("flatBtn")
        self.folder_btn.clicked.connect(self._open_selected_dir)
        h.addWidget(self.folder_btn)

        self.options_btn = QPushButton("Options")
        self.options_btn.setObjectName("flatBtn")
        self.options_btn.clicked.connect(self._open_game_settings)
        h.addWidget(self.options_btn)
        return bar

    def _on_nav(self, idx: int) -> None:
        self.stack.setCurrentIndex(idx)
        for i, b in enumerate(self.nav_buttons):
            b.setChecked(i == idx)
        self.search_box.setVisible(idx == 0)
        if idx == 3:
            self.refresh_saves_and_users()

    # ---- Library ----
    def _build_library_page(self) -> QWidget:
        page = QWidget()
        v = QVBoxLayout(page)
        v.setContentsMargins(0, 0, 0, 0)
        v.setSpacing(0)

        self.hero = HeroPanel()
        self.hero.play_btn.clicked.connect(self._launch_selected)
        self.hero.stop_btn.clicked.connect(self._stop_game)
        self.hero.more_btn.clicked.connect(self._show_hero_menu)
        v.addWidget(self.hero, 1)

        rail = QWidget()
        rv = QVBoxLayout(rail)
        rv.setContentsMargins(28, 14, 28, 10)
        rv.setSpacing(10)

        head = QHBoxLayout()
        head.setSpacing(10)
        self.rail_title = QLabel("Your Library")
        self.rail_title.setObjectName("sectionTitle")
        head.addWidget(self.rail_title)
        self.rail_count = QLabel("")
        self.rail_count.setObjectName("sectionNote")
        head.addWidget(self.rail_count)
        head.addStretch(1)

        self.show_profiles = QPushButton("Show profiles")
        self.show_profiles.setObjectName("chip")
        self.show_profiles.setCheckable(True)
        self.show_profiles.setCursor(Qt.CursorShape.PointingHandCursor)
        self.show_profiles.toggled.connect(self._apply_library_filter)
        head.addWidget(self.show_profiles)

        self.build_btn = QPushButton("Build game")
        self.build_btn.setObjectName("chip")
        self.build_btn.setCursor(Qt.CursorShape.PointingHandCursor)
        self.build_btn.clicked.connect(lambda: self._on_nav(1))
        head.addWidget(self.build_btn)

        refresh_btn = QPushButton("Refresh")
        refresh_btn.setObjectName("chip")
        refresh_btn.setCursor(Qt.CursorShape.PointingHandCursor)
        refresh_btn.clicked.connect(self.refresh_library)
        head.addWidget(refresh_btn)
        rv.addLayout(head)

        self.rail_scroll = QScrollArea()
        self.rail_scroll.setWidgetResizable(True)
        self.rail_scroll.setHorizontalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAsNeeded)
        self.rail_scroll.setVerticalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
        self.rail_scroll.setFixedHeight(176)
        self.rail_inner = QWidget()
        self.rail_layout = QHBoxLayout(self.rail_inner)
        self.rail_layout.setContentsMargins(0, 0, 0, 6)
        self.rail_layout.setSpacing(16)
        self.rail_layout.setAlignment(Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignTop)
        self.rail_scroll.setWidget(self.rail_inner)
        rv.addWidget(self.rail_scroll)

        self.empty_lbl = QLabel("No prepared games yet. Open Builds to prepare one from your own NSP, NUP or dump folder.")
        self.empty_lbl.setObjectName("muted")
        self.empty_lbl.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.empty_lbl.setFixedHeight(120)
        rv.addWidget(self.empty_lbl)
        v.addWidget(rail)

        # Game output drawer (hidden until toggled / a game starts)
        self.log_frame = QFrame()
        self.log_frame.setObjectName("card")
        lv = QVBoxLayout(self.log_frame)
        lv.setContentsMargins(14, 10, 14, 12)
        lv.setSpacing(6)
        lhead = QHBoxLayout()
        ltitle = QLabel("Game output")
        ltitle.setObjectName("sectionNote")
        lhead.addWidget(ltitle)
        lhead.addStretch(1)
        close_log = QPushButton("Hide")
        close_log.setObjectName("flatBtn")
        close_log.clicked.connect(lambda: self.log_toggle.setChecked(False))
        lhead.addWidget(close_log)
        lv.addLayout(lhead)
        self.game_console = QPlainTextEdit()
        self.game_console.setReadOnly(True)
        self.game_console.setMaximumBlockCount(4000)
        self.game_console.setFont(QFont("Monospace", 9))
        self.game_console.setMaximumHeight(150)
        lv.addWidget(self.game_console)
        self.log_frame.setVisible(False)
        v.addWidget(self.log_frame)
        return page

    def refresh_library(self) -> None:
        self.games = discover_games(self.repo_root, self.cfg.data.get("library_dirs", []))
        self._apply_library_filter()

    def _set_log_visible(self, visible: bool) -> None:
        self.log_frame.setVisible(visible)
        if self.log_toggle.isChecked() != visible:
            self.log_toggle.setChecked(visible)

    def _apply_library_filter(self) -> None:
        q = self.search_box.text().strip().lower()
        show_profiles = self.show_profiles.isChecked()
        visible = []
        for g in self.games:
            if not show_profiles and g.status == "Profile Only":
                continue
            if q and q not in g.name.lower() and q not in g.title_id.lower():
                continue
            visible.append(g)
        self._visible_games = visible

        # rebuild rail
        while self.rail_layout.count():
            item = self.rail_layout.takeAt(0)
            w = item.widget()
            if w is not None:
                w.deleteLater()
        self.cover_cards = {}
        for g in visible:
            card = CoverCard(g)
            card.clicked.connect(self._select_game)
            card.activated.connect(self._activate_game)
            self.rail_layout.addWidget(card)
            self.cover_cards[g.title_id] = card
        self.rail_layout.addStretch(1)

        has_prepared = any(g.status != "Profile Only" for g in visible)
        self.rail_scroll.setVisible(bool(visible))
        self.empty_lbl.setVisible(not visible)
        self.rail_title.setText("Your Library")
        self.rail_count.setText(
            f"{len(visible)} shown" if not show_profiles else f"{len(visible)} including profiles"
        )

        # keep selection if still visible, else the game played last, else first Ready, else first
        keep = self.selected_game.title_id if self.selected_game else self.cfg.data.get("last_game", "")
        chosen = next((g for g in visible if g.title_id == keep), None)
        if chosen is None:
            chosen = next((g for g in visible if g.status == "Ready"), visible[0] if visible else None)
        self._select_game(chosen.title_id if chosen else None, persist=False)

        ready_n = sum(1 for g in self.games if g.status == "Ready")
        self.status_badge.setText(f"{ready_n} ready   •   {len(self.games)} titles")
        _ = has_prepared

    def _select_game(self, title_id: Optional[str], persist: bool = True) -> None:
        if title_id is None:
            self.selected_game = None
        else:
            self.selected_game = next((g for g in self._visible_games if g.title_id == title_id), None)
        if persist and self.selected_game and self.cfg.data.get("last_game") != self.selected_game.title_id:
            self.cfg.data["last_game"] = self.selected_game.title_id
            self.cfg.save()
        for tid, card in self.cover_cards.items():
            card.set_selected(self.selected_game is not None and tid == self.selected_game.title_id)
        if self.selected_game is not None:
            tid = self.selected_game.title_id
            QTimer.singleShot(0, lambda t=tid: self._scroll_to_card(t))

        g = self.selected_game
        if g is None:
            empty = not self._visible_games
            self.hero.set_game(
                None,
                "Prepare a Switch game in Builds to get started." if empty else "Select a game below.",
            )
        else:
            self.hero.set_game(g)
        self._update_library_buttons()

    def _scroll_to_card(self, title_id: str) -> None:
        card = self.cover_cards.get(title_id)
        if card is not None and card.isVisible():
            self.rail_scroll.ensureWidgetVisible(card, 32, 0)

    def _activate_game(self, title_id: str) -> None:
        self._select_game(title_id)
        self._launch_selected()

    def _selected_game(self) -> Optional[GameEntry]:
        return self.selected_game

    def _update_library_buttons(self) -> None:
        g = self.selected_game
        running = self.game_proc is not None and self.game_proc.state() != QProcess.ProcessState.NotRunning
        ready = bool(g and g.status == "Ready" and not running)
        self.hero.play_btn.setEnabled(ready)
        self.hero.play_btn.setText("▶  Play")
        self.hero.stop_btn.setVisible(running)
        self.hero.more_btn.setEnabled(g is not None)
        self.options_btn.setEnabled(g is not None)
        self.folder_btn.setEnabled(bool(g and g.build_dir and g.build_dir.is_dir()))

    def _show_hero_menu(self) -> None:
        g = self.selected_game
        menu = QMenu(self)
        act_opts = menu.addAction("Options…")
        act_opts.setEnabled(g is not None)
        act_opts.triggered.connect(self._open_game_settings)
        act_folder = menu.addAction("Open build folder")
        act_folder.setEnabled(bool(g and g.build_dir and g.build_dir.is_dir()))
        act_folder.triggered.connect(self._open_selected_dir)
        act_save = menu.addAction("Open save folder")
        act_save.setEnabled(bool(g and g.save_dir and g.save_dir.is_dir()))
        act_save.triggered.connect(self._open_game_save)
        menu.addSeparator()
        act_log = menu.addAction("Game log")
        act_log.triggered.connect(lambda: self.log_toggle.setChecked(not self.log_toggle.isChecked()))
        if g and g.status != "Ready":
            menu.addSeparator()
            hint = menu.addAction("Prepare this game in Builds…")
            hint.triggered.connect(lambda: self._on_nav(1))
        menu.exec(self.hero.more_btn.mapToGlobal(self.hero.more_btn.rect().bottomLeft()))

    def _open_game_settings(self) -> None:
        g = self.selected_game
        if not g:
            return
        dlg = GameSettingsDialog(g, self.cfg, self)
        if dlg.exec() == QDialog.DialogCode.Accepted:
            self._apply_library_filter()
            self.status_badge.setText(f"Options saved for {g.name}")

    def _launch_selected(self) -> None:
        g = self.selected_game
        if not g or g.status != "Ready" or not g.run_script:
            return
        self.game_console.clear()
        self.game_console.appendPlainText(f"Launching {g.name} ({g.title_id})…")
        self._set_log_visible(True)

        proc = QProcess(self)
        env = QProcessEnvironment.systemEnvironment()
        for k, v in self.cfg.build_launch_env(g.title_id).items():
            env.insert(k, v)
            self.game_console.appendPlainText(f"  {k}={v}")
        proc.setProcessEnvironment(env)
        proc.setWorkingDirectory(str(g.build_dir))
        proc.setProcessChannelMode(QProcess.ProcessChannelMode.MergedChannels)
        proc.readyReadStandardOutput.connect(lambda: self._drain_process(proc, self.game_console))
        proc.finished.connect(self._on_game_finished)
        proc.start("/bin/sh", [str(g.run_script)])
        self.game_proc = proc
        self._update_library_buttons()

    def _stop_game(self) -> None:
        if self.game_proc and self.game_proc.state() != QProcess.ProcessState.NotRunning:
            self.game_proc.terminate()
            if not self.game_proc.waitForFinished(3000):
                self.game_proc.kill()

    def _on_game_finished(self, code: int, _status) -> None:
        self.game_console.appendPlainText(f"\n[process exited with code {code}]")
        self.game_proc = None
        self._update_library_buttons()

    def _open_selected_dir(self) -> None:
        g = self.selected_game
        if g and g.build_dir and g.build_dir.is_dir():
            QDesktopServices.openUrl(QUrl.fromLocalFile(str(g.build_dir)))

    # ---- Builds ----
    def _page_header(self, title: str, note: str = "") -> QVBoxLayout:
        box = QVBoxLayout()
        box.setSpacing(2)
        t = QLabel(title)
        t.setObjectName("pageTitle")
        box.addWidget(t)
        if note:
            n = QLabel(note)
            n.setObjectName("sectionNote")
            n.setWordWrap(True)
            box.addWidget(n)
        return box

    def _build_builds_page(self) -> QWidget:
        page = QWidget()
        v = QVBoxLayout(page)
        v.setContentsMargins(28, 20, 28, 16)
        v.setSpacing(14)
        v.addLayout(self._page_header(
            "Builds",
            "Prepare a Switch game for Asahi Linux from your own NSP folder, .nup container or dump folder.",
        ))

        card = QFrame()
        card.setObjectName("card")
        cl = QVBoxLayout(card)
        cl.setContentsMargins(20, 16, 20, 16)
        cl.setSpacing(10)
        ctitle = QLabel("Game source")
        ctitle.setObjectName("sectionTitle")
        cl.addWidget(ctitle)

        form = QFormLayout()
        form.setSpacing(10)
        form.setLabelAlignment(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)

        src_row = QHBoxLayout()
        src_row.setSpacing(8)
        self.comp_source = QLineEdit()
        self.comp_source.setPlaceholderText("Folder of NSPs, .nup file, or dump folder (base/, updates/, dlc/)")
        src_dir_btn = QPushButton("Folder…")
        src_dir_btn.clicked.connect(lambda: self._pick_dir(self.comp_source, "Select NSP / Dump Folder"))
        src_file_btn = QPushButton("File…")
        src_file_btn.clicked.connect(lambda: self._pick_file(self.comp_source, "Select .nup / .nsp", "Switch Packages (*.nup *.nsp);;All Files (*)"))
        src_row.addWidget(self.comp_source, 1)
        src_row.addWidget(src_dir_btn)
        src_row.addWidget(src_file_btn)
        form.addRow("Game files", src_row)

        keys_row = QHBoxLayout()
        keys_row.setSpacing(8)
        self.comp_keys = QLineEdit()
        default_keys = self.cfg.data.get("keys_path") or (
            str(Path.home() / ".switch" / "prod.keys") if (Path.home() / ".switch" / "prod.keys").is_file() else ""
        )
        self.comp_keys.setText(default_keys)
        self.comp_keys.setPlaceholderText("Path to prod.keys (needed for NSPs; optional for .nup/dump)")
        keys_btn = QPushButton("Browse…")
        keys_btn.clicked.connect(lambda: self._pick_file(self.comp_keys, "Select prod.keys", "Keys (*.keys);;All Files (*)"))
        keys_row.addWidget(self.comp_keys, 1)
        keys_row.addWidget(keys_btn)
        form.addRow("prod.keys", keys_row)

        work_row = QHBoxLayout()
        work_row.setSpacing(8)
        self.comp_work = QLineEdit()
        self.comp_work.setPlaceholderText("Optional: defaults to <source>/<title_id>_build")
        work_btn = QPushButton("Folder…")
        work_btn.clicked.connect(lambda: self._pick_dir(self.comp_work, "Select Output Build Directory"))
        work_row.addWidget(self.comp_work, 1)
        work_row.addWidget(work_btn)
        form.addRow("Output folder", work_row)

        opt_row = QHBoxLayout()
        opt_row.setSpacing(10)
        self.comp_tid = QLineEdit()
        self.comp_tid.setPlaceholderText("Auto-detect")
        self.comp_tid.setFixedWidth(160)
        self.comp_jobs = QSpinBox()
        self.comp_jobs.setRange(0, max(1, os.cpu_count() or 8))
        self.comp_jobs.setValue(0)
        self.comp_jobs.setSpecialValueText("Auto")
        self.comp_skip_shaders = QCheckBox("Skip shaders")
        self.comp_skip_host = QCheckBox("Skip host build")
        opt_row.addWidget(QLabel("Title ID"))
        opt_row.addWidget(self.comp_tid)
        opt_row.addSpacing(8)
        opt_row.addWidget(QLabel("Workers"))
        opt_row.addWidget(self.comp_jobs)
        opt_row.addSpacing(8)
        opt_row.addWidget(self.comp_skip_shaders)
        opt_row.addWidget(self.comp_skip_host)
        opt_row.addStretch(1)
        form.addRow("Options", opt_row)
        cl.addLayout(form)

        ctrl = QHBoxLayout()
        ctrl.setSpacing(10)
        self.compile_btn = QPushButton("Build game")
        self.compile_btn.setObjectName("primaryBtn")
        self.compile_btn.setCursor(Qt.CursorShape.PointingHandCursor)
        self.compile_btn.clicked.connect(self._start_compile)
        self.cancel_compile_btn = QPushButton("Cancel")
        self.cancel_compile_btn.setObjectName("dangerBtn")
        self.cancel_compile_btn.setEnabled(False)
        self.cancel_compile_btn.clicked.connect(self._cancel_compile)
        ctrl.addWidget(self.compile_btn)
        ctrl.addWidget(self.cancel_compile_btn)
        ctrl.addStretch(1)
        cl.addLayout(ctrl)

        self.compile_stage = QLabel("Idle — select a game source to begin.")
        self.compile_stage.setObjectName("sectionNote")
        cl.addWidget(self.compile_stage)
        self.compile_progress = QProgressBar()
        self.compile_progress.setRange(0, 100)
        self.compile_progress.setValue(0)
        self.compile_progress.setTextVisible(False)
        cl.addWidget(self.compile_progress)
        v.addWidget(card)

        log_card = QFrame()
        log_card.setObjectName("card")
        ll = QVBoxLayout(log_card)
        ll.setContentsMargins(16, 12, 16, 14)
        ll.setSpacing(8)
        ltitle = QLabel("Build log")
        ltitle.setObjectName("sectionNote")
        ll.addWidget(ltitle)
        self.compile_log = QPlainTextEdit()
        self.compile_log.setReadOnly(True)
        self.compile_log.setFont(QFont("Monospace", 9))
        ll.addWidget(self.compile_log)
        v.addWidget(log_card, 1)
        return page

    def _start_compile(self) -> None:
        source = self.comp_source.text().strip()
        if not source or not Path(source).exists():
            QMessageBox.warning(self, "Missing source", "Please choose an existing NSP folder, .nup file, or dump directory.")
            return
        keys = self.comp_keys.text().strip()
        if keys:
            self.cfg.data["keys_path"] = keys
            self.cfg.save()
        cmd = build_compile_command(
            self.repo_root,
            source=source,
            keys=keys,
            work_dir=self.comp_work.text().strip(),
            title_id=self.comp_tid.text().strip(),
            jobs=self.comp_jobs.value(),
            skip_shaders=self.comp_skip_shaders.isChecked(),
            skip_host=self.comp_skip_host.isChecked(),
        )
        self.compile_log.clear()
        self.compile_log.appendPlainText("Running: " + " ".join(shlex.quote(x) for x in cmd if x != keys))
        self.compile_progress.setRange(0, 0)
        self.compile_stage.setText("Starting build_asahi_from_nsp.py…")

        proc = QProcess(self)
        proc.setWorkingDirectory(str(self.repo_root))
        proc.setProcessChannelMode(QProcess.ProcessChannelMode.MergedChannels)
        proc.readyReadStandardOutput.connect(lambda: self._drain_compile(proc))
        proc.finished.connect(self._on_compile_finished)
        proc.start(cmd[0], cmd[1:])
        self.compile_proc = proc
        self.compile_btn.setEnabled(False)
        self.cancel_compile_btn.setEnabled(True)

    def _drain_compile(self, proc: QProcess) -> None:
        data = bytes(proc.readAllStandardOutput()).decode("utf-8", errors="replace")
        if not data:
            return
        self.compile_log.appendPlainText(data.rstrip("\n"))
        low = data.lower()
        stages = [
            ("extract", 20, "Extracting NSP / RomFS…"),
            ("patch_nso", 40, "Rewriting AArch64 NSO modules…"),
            ("shader_split", 55, "Splitting shaders…"),
            ("dmsh_build", 75, "Compiling SPIR-V shaders…"),
            ("build_asahi", 90, "Building per-profile Asahi host runtime…"),
        ]
        for needle, pct, label in stages:
            if needle in low:
                self.compile_progress.setRange(0, 100)
                self.compile_progress.setValue(pct)
                self.compile_stage.setText(label)

    def _cancel_compile(self) -> None:
        if self.compile_proc and self.compile_proc.state() != QProcess.ProcessState.NotRunning:
            self.compile_proc.terminate()
            if not self.compile_proc.waitForFinished(3000):
                self.compile_proc.kill()

    def _on_compile_finished(self, code: int, _status) -> None:
        self.compile_proc = None
        self.compile_btn.setEnabled(True)
        self.cancel_compile_btn.setEnabled(False)
        self.compile_progress.setRange(0, 100)
        if code == 0:
            self.compile_progress.setValue(100)
            self.compile_stage.setText("Build complete — library refreshed.")
            src_parent = str(Path(self.comp_source.text().strip()).resolve().parent)
            if src_parent not in self.cfg.data["library_dirs"]:
                self.cfg.data["library_dirs"].append(src_parent)
                self.cfg.save()
                self._sync_settings_ui()
            self.refresh_library()
            self._on_nav(0)
        else:
            self.compile_stage.setText(f"Build stopped (exit code {code}). See the log below.")

    # ---- Settings ----
    def _build_settings_page(self) -> QWidget:
        page = QWidget()
        v = QVBoxLayout(page)
        v.setContentsMargins(28, 20, 28, 16)
        v.setSpacing(14)
        v.addLayout(self._page_header("Settings", "Defaults applied to every game; per-game options override them."))

        gfx_box = QFrame()
        gfx_box.setObjectName("card")
        gv = QVBoxLayout(gfx_box)
        gv.setContentsMargins(20, 16, 20, 16)
        gv.setSpacing(10)
        gt = QLabel("Graphics, Performance & Audio")
        gt.setObjectName("sectionTitle")
        gv.addWidget(gt)
        gform = QFormLayout()
        gform.setSpacing(10)
        gform.setLabelAlignment(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)

        self.set_fps = QComboBox()
        self.set_fps.addItem("60 FPS (default)", "60")
        self.set_fps.addItem("30 FPS (power saver)", "30")
        self.set_fps.addItem("Uncapped (DM_FPS_HOLD=off)", "uncapped")
        gform.addRow("Frame rate", self.set_fps)

        scale_row = QHBoxLayout()
        self.set_scale = QSlider(Qt.Orientation.Horizontal)
        self.set_scale.setRange(50, 100)
        self.set_scale.setSingleStep(5)
        self.set_scale_lbl = QLabel("100%")
        self.set_scale_slider_lbl = self.set_scale_lbl
        self.set_scale.valueChanged.connect(lambda v: self.set_scale_lbl.setText(f"{v}%"))
        scale_row.addWidget(self.set_scale, 1)
        scale_row.addWidget(self.set_scale_lbl)
        gform.addRow("Render scale", scale_row)

        self.set_upscaler = QComboBox()
        for value, label in PRESENT_UPSCALERS:
            self.set_upscaler.addItem(label, value)
        self.set_upscaler.setToolTip(UPSCALE_TOOLTIP)
        self.set_upscaler.currentIndexChanged.connect(self._sync_upscaler_controls)
        gform.addRow("Present upscaler", self.set_upscaler)

        sharp_row = QHBoxLayout()
        self.set_sharpness = QSlider(Qt.Orientation.Horizontal)
        self.set_sharpness.setRange(0, 200)
        self.set_sharpness.setSingleStep(5)
        self.set_sharpness.setTickInterval(25)
        self.set_sharpness.setToolTip(
            "FSR 1 RCAS sharpening in stops: 0 is strongest, 0.25 is AMD's default; larger values soften sharpening."
        )
        self.set_sharpness_lbl = QLabel(format_sharpness_label(DEFAULT_PRESENT_SHARPNESS))
        self.set_sharpness_slider_lbl = self.set_sharpness_lbl
        self.set_sharpness.valueChanged.connect(
            lambda v: self.set_sharpness_lbl.setText(format_sharpness_label(v))
        )
        sharp_row.addWidget(self.set_sharpness, 1)
        sharp_row.addWidget(self.set_sharpness_lbl)
        self._set_sharpness_row = sharp_row
        gform.addRow("FSR 1 sharpness", sharp_row)

        self.set_game_upscaler = QComboBox()
        for value, label in GAME_UPSCALERS:
            self.set_game_upscaler.addItem(label, value)
        self.set_game_upscaler.setToolTip(GAME_UPSCALE_TOOLTIP)
        self.set_game_upscaler.currentIndexChanged.connect(self._sync_upscaler_controls)
        gform.addRow("Game's upscaler", self.set_game_upscaler)

        gsharp_row = QHBoxLayout()
        self.set_game_sharpness = QSlider(Qt.Orientation.Horizontal)
        self.set_game_sharpness.setRange(0, 200)
        self.set_game_sharpness.setSingleStep(5)
        self.set_game_sharpness.setTickInterval(25)
        self.set_game_sharpness.setToolTip(
            "Game FSR 1 RCAS sharpening in stops: 0 is strongest, 0.25 is AMD's default; larger values soften sharpening."
        )
        self.set_game_sharpness_lbl = QLabel(format_sharpness_label(DEFAULT_GAME_SHARPNESS))
        self.set_game_sharpness.valueChanged.connect(
            lambda v: self.set_game_sharpness_lbl.setText(format_sharpness_label(v))
        )
        gsharp_row.addWidget(self.set_game_sharpness, 1)
        gsharp_row.addWidget(self.set_game_sharpness_lbl)
        self._set_game_sharpness_row = gsharp_row
        gform.addRow("Game FSR 1 sharpness", gsharp_row)

        self.set_fullscreen = QCheckBox("Start games in fullscreen (DM_FULLSCREEN=1)")
        self.set_hdr = QCheckBox("HDR PQ output (DM_HDR=on)")
        self.set_mute = QCheckBox("Mute audio (DM_AUDIO_MUTE=1)")
        gform.addRow("", self.set_fullscreen)
        gform.addRow("", self.set_hdr)
        gform.addRow("", self.set_mute)

        self.set_net = QComboBox()
        self.set_net.addItems(["off", "lan", "online"])
        gform.addRow("Network", self.set_net)

        self.set_extra_env = QLineEdit()
        self.set_extra_env.setPlaceholderText("e.g. NX_VK_PROF=1 DM_LAN_PEERS=192.168.1.50")
        gform.addRow("Extra env", self.set_extra_env)
        gv.addLayout(gform)
        v.addWidget(gfx_box)

        lib_box = QFrame()
        lib_box.setObjectName("card")
        lv = QVBoxLayout(lib_box)
        lv.setContentsMargins(20, 16, 20, 16)
        lv.setSpacing(10)
        lt = QLabel("Library folders")
        lt.setObjectName("sectionTitle")
        lv.addWidget(lt)
        self.lib_list = QListWidget()
        self.lib_list.setMaximumHeight(100)
        lv.addWidget(self.lib_list)
        lbtns = QHBoxLayout()
        add_dir = QPushButton("Add folder…")
        add_dir.clicked.connect(self._add_library_dir)
        rem_dir = QPushButton("Remove selected")
        rem_dir.clicked.connect(self._remove_library_dir)
        lbtns.addWidget(add_dir)
        lbtns.addWidget(rem_dir)
        lbtns.addStretch()
        lv.addLayout(lbtns)
        v.addWidget(lib_box)

        btns = QHBoxLayout()
        btns.setSpacing(10)
        save_btn = QPushButton("Save settings")
        save_btn.setObjectName("primaryBtn")
        save_btn.setCursor(Qt.CursorShape.PointingHandCursor)
        save_btn.clicked.connect(self._save_settings)
        reset_btn = QPushButton("Reset to defaults")
        reset_btn.clicked.connect(self._reset_settings)
        btns.addWidget(save_btn)
        btns.addWidget(reset_btn)
        btns.addStretch(1)
        v.addLayout(btns)
        v.addStretch(1)

        self._sync_settings_ui()
        return page

    def _sync_upscaler_controls(self, _index: int = 0) -> None:
        if not hasattr(self, "set_sharpness"):
            return
        fsr = self.set_upscaler.currentData() == "fsr1"
        self.set_sharpness.setEnabled(fsr)
        if hasattr(self, "_set_sharpness_row"):
            self._set_sharpness_row.setEnabled(fsr)
        if hasattr(self, "set_game_sharpness"):
            gfsr = self.set_game_upscaler.currentData() == "fsr1"
            self.set_game_sharpness.setEnabled(gfsr)
            if hasattr(self, "_set_game_sharpness_row"):
                self._set_game_sharpness_row.setEnabled(gfsr)

    def _sync_settings_ui(self) -> None:
        d = self.cfg.data
        idx = self.set_fps.findData(d.get("fps_mode", "60"))
        self.set_fps.setCurrentIndex(idx if idx >= 0 else 0)
        self.set_scale.setValue(int(d.get("render_scale", 100)))
        uidx = self.set_upscaler.findData(d.get("present_upscale", "off"))
        self.set_upscaler.setCurrentIndex(uidx if uidx >= 0 else 0)
        try:
            sharpness = int(d.get("present_sharpness", DEFAULT_PRESENT_SHARPNESS))
        except (TypeError, ValueError):
            sharpness = DEFAULT_PRESENT_SHARPNESS
        self.set_sharpness.setValue(max(0, min(200, sharpness)))
        guidx = self.set_game_upscaler.findData(d.get("game_upscaler", "game"))
        self.set_game_upscaler.setCurrentIndex(guidx if guidx >= 0 else 0)
        try:
            game_sharpness = int(d.get("game_sharpness", DEFAULT_GAME_SHARPNESS))
        except (TypeError, ValueError):
            game_sharpness = DEFAULT_GAME_SHARPNESS
        self.set_game_sharpness.setValue(max(0, min(200, game_sharpness)))
        self._sync_upscaler_controls()
        self.set_fullscreen.setChecked(bool(d.get("fullscreen", False)))
        self.set_hdr.setChecked(bool(d.get("hdr", False)))
        self.set_mute.setChecked(bool(d.get("audio_mute", False)))
        nidx = self.set_net.findText(d.get("network", "off"))
        self.set_net.setCurrentIndex(nidx if nidx >= 0 else 0)
        self.set_extra_env.setText(str(d.get("extra_env", "")))
        self.lib_list.clear()
        for p in d.get("library_dirs", []):
            self.lib_list.addItem(p)

    def _add_library_dir(self) -> None:
        chosen = QFileDialog.getExistingDirectory(self, "Add Game Library Directory", str(Path.home()))
        if chosen and chosen not in self.cfg.data["library_dirs"]:
            self.cfg.data["library_dirs"].append(chosen)
            self._sync_settings_ui()
            self.cfg.save()
            self.refresh_library()

    def _remove_library_dir(self) -> None:
        row = self.lib_list.currentRow()
        if 0 <= row < len(self.cfg.data["library_dirs"]):
            self.cfg.data["library_dirs"].pop(row)
            self._sync_settings_ui()
            self.cfg.save()
            self.refresh_library()

    def _save_settings(self) -> None:
        self.cfg.data["fps_mode"] = self.set_fps.currentData()
        self.cfg.data["render_scale"] = self.set_scale.value()
        self.cfg.data["present_upscale"] = self.set_upscaler.currentData()
        self.cfg.data["present_sharpness"] = self.set_sharpness.value()
        self.cfg.data["game_upscaler"] = self.set_game_upscaler.currentData()
        self.cfg.data["game_sharpness"] = self.set_game_sharpness.value()
        self.cfg.data["fullscreen"] = self.set_fullscreen.isChecked()
        self.cfg.data["hdr"] = self.set_hdr.isChecked()
        self.cfg.data["audio_mute"] = self.set_mute.isChecked()
        self.cfg.data["network"] = self.set_net.currentText()
        self.cfg.data["extra_env"] = self.set_extra_env.text().strip()
        self.cfg.save()
        self.status_badge.setText("Settings saved")

    def _reset_settings(self) -> None:
        self.cfg.data = default_settings()
        self.cfg.save()
        self._sync_settings_ui()
        self.status_badge.setText("Settings reset to defaults")

    # ---- Saves & Users ----
    def _build_saves_users_page(self) -> QWidget:
        page = QWidget()
        v = QVBoxLayout(page)
        v.setContentsMargins(28, 20, 28, 16)
        v.setSpacing(14)
        v.addLayout(self._page_header("Saves & Users", "Back up local saves and manage local Switch profiles."))

        saves_box = QFrame()
        saves_box.setObjectName("card")
        sv = QVBoxLayout(saves_box)
        sv.setContentsMargins(20, 16, 20, 16)
        sv.setSpacing(10)
        st = QLabel("Game saves")
        st.setObjectName("sectionTitle")
        sv.addWidget(st)
        self.saves_table = QTableWidget(0, 3)
        self.saves_table.setHorizontalHeaderLabels(["Game", "Save folder", "Size"])
        self.saves_table.setSelectionBehavior(QTableWidget.SelectionBehavior.SelectRows)
        self.saves_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.saves_table.verticalHeader().setVisible(False)
        shdr = self.saves_table.horizontalHeader()
        shdr.setSectionResizeMode(0, QHeaderView.ResizeMode.ResizeToContents)
        shdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        shdr.setSectionResizeMode(2, QHeaderView.ResizeMode.ResizeToContents)
        sv.addWidget(self.saves_table)

        sbtns = QHBoxLayout()
        sbtns.setSpacing(8)
        bkp_btn = QPushButton("Backup save (.tar.gz)")
        bkp_btn.setObjectName("primaryBtn")
        bkp_btn.setCursor(Qt.CursorShape.PointingHandCursor)
        bkp_btn.clicked.connect(self._backup_selected_save)
        rst_btn = QPushButton("Restore backup…")
        rst_btn.clicked.connect(self._restore_selected_save)
        open_s = QPushButton("Open save folder")
        open_s.clicked.connect(self._open_selected_save)
        sbtns.addWidget(bkp_btn)
        sbtns.addWidget(rst_btn)
        sbtns.addWidget(open_s)
        sbtns.addStretch(1)
        sv.addLayout(sbtns)
        v.addWidget(saves_box, 1)

        users_box = QFrame()
        users_box.setObjectName("card")
        uv = QVBoxLayout(users_box)
        uv.setContentsMargins(20, 16, 20, 16)
        uv.setSpacing(10)
        ut = QLabel("Local Switch users")
        ut.setObjectName("sectionTitle")
        uv.addWidget(ut)
        self.users_list = QListWidget()
        self.users_list.setMaximumHeight(120)
        uv.addWidget(self.users_list)
        ubtns = QHBoxLayout()
        ubtns.setSpacing(8)
        add_u = QPushButton("Add user")
        add_u.clicked.connect(self._add_user)
        ren_u = QPushButton("Rename")
        ren_u.clicked.connect(self._rename_user)
        del_u = QPushButton("Delete")
        del_u.setObjectName("dangerBtn")
        del_u.clicked.connect(self._delete_user)
        ubtns.addWidget(add_u)
        ubtns.addWidget(ren_u)
        ubtns.addWidget(del_u)
        ubtns.addStretch(1)
        uv.addLayout(ubtns)
        v.addWidget(users_box)
        return page

    def _users_file(self) -> Path:
        d = data_dir() / "users"
        d.mkdir(parents=True, exist_ok=True)
        return d / "profiles.json"

    def _load_users(self) -> List[str]:
        f = self._users_file()
        if f.is_file():
            try:
                val = json.loads(f.read_text(encoding="utf-8"))
                if isinstance(val, list) and val:
                    return [str(x) for x in val]
            except Exception:
                pass
        return ["Player 1"]

    def _save_users(self, users: List[str]) -> None:
        self._users_file().write_text(json.dumps(users, indent=2) + "\n", encoding="utf-8")

    def refresh_saves_and_users(self) -> None:
        self._save_games = [g for g in self.games if g.save_dir and g.save_dir.is_dir()]
        self.saves_table.setRowCount(len(self._save_games))
        for row, g in enumerate(self._save_games):
            total = sum(p.stat().st_size for p in g.save_dir.rglob("*") if p.is_file())
            self.saves_table.setItem(row, 0, QTableWidgetItem(g.name))
            self.saves_table.setItem(row, 1, QTableWidgetItem(str(g.save_dir)))
            self.saves_table.setItem(row, 2, QTableWidgetItem(f"{total / 1024.0:.1f} KiB"))
        self.users_list.clear()
        for u in self._load_users():
            self.users_list.addItem(u)

    def _selected_save_game(self) -> Optional[GameEntry]:
        row = self.saves_table.currentRow()
        if 0 <= row < len(getattr(self, "_save_games", [])):
            return self._save_games[row]
        return None

    def _backup_selected_save(self) -> None:
        g = self._selected_save_game()
        if not g or not g.save_dir:
            return
        stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        bdir = data_dir() / "backups" / g.title_id
        bdir.mkdir(parents=True, exist_ok=True)
        out = bdir / f"{g.title_id}-{stamp}.tar.gz"
        with tarfile.open(out, "w:gz") as tf:
            tf.add(g.save_dir, arcname="save")
        QMessageBox.information(self, "Backup created", f"Saved backup to:\n{out}")

    def _restore_selected_save(self) -> None:
        g = self._selected_save_game()
        if not g or not g.save_dir:
            return
        archive, _ = QFileDialog.getOpenFileName(
            self, "Select Save Backup", str(data_dir() / "backups"), "Archives (*.tar.gz)"
        )
        if not archive:
            return
        with tarfile.open(archive, "r:gz") as tf:
            tf.extractall(g.save_dir.parent)
        self.refresh_saves_and_users()
        QMessageBox.information(self, "Save restored", f"Restored save for {g.name}.")

    def _open_selected_save(self) -> None:
        g = self._selected_save_game()
        if g and g.save_dir:
            QDesktopServices.openUrl(QUrl.fromLocalFile(str(g.save_dir)))

    def _open_game_save(self) -> None:
        g = self._selected_game()
        if g and g.save_dir:
            QDesktopServices.openUrl(QUrl.fromLocalFile(str(g.save_dir)))

    def _add_user(self) -> None:
        name, ok = QInputDialog.getText(self, "Add Local User", "User name:")
        if ok and name.strip():
            users = self._load_users()
            users.append(name.strip())
            self._save_users(users)
            self.refresh_saves_and_users()

    def _rename_user(self) -> None:
        row = self.users_list.currentRow()
        users = self._load_users()
        if 0 <= row < len(users):
            name, ok = QInputDialog.getText(self, "Rename User", "New name:", text=users[row])
            if ok and name.strip():
                users[row] = name.strip()
                self._save_users(users)
                self.refresh_saves_and_users()

    def _delete_user(self) -> None:
        row = self.users_list.currentRow()
        users = self._load_users()
        if len(users) <= 1:
            QMessageBox.information(self, "Cannot delete", "At least one local user must exist.")
            return
        if 0 <= row < len(users):
            users.pop(row)
            self._save_users(users)
            self.refresh_saves_and_users()

    # ---- Helpers ----
    def _pick_dir(self, target: QLineEdit, title: str) -> None:
        chosen = QFileDialog.getExistingDirectory(self, title, target.text() or str(Path.home()))
        if chosen:
            target.setText(chosen)

    def _pick_file(self, target: QLineEdit, title: str, filt: str) -> None:
        chosen, _ = QFileDialog.getOpenFileName(self, title, target.text() or str(Path.home()), filt)
        if chosen:
            target.setText(chosen)

    def _drain_process(self, proc: QProcess, widget: QPlainTextEdit) -> None:
        data = bytes(proc.readAllStandardOutput()).decode("utf-8", errors="replace")
        if data:
            widget.appendPlainText(data.rstrip("\n"))


def run_self_test(repo_root: Path) -> int:
    import tempfile

    with tempfile.TemporaryDirectory() as td:
        cfg = ConfigStore(Path(td) / "gui.json")
        cfg.data["fps_mode"] = "uncapped"
        cfg.data["render_scale"] = 85
        cfg.save()
        cfg2 = ConfigStore(Path(td) / "gui.json")
        assert cfg2.data["fps_mode"] == "uncapped"
        env = cfg2.build_launch_env()
        assert env.get("DM_FPS_HOLD") == "off"
        assert env.get("DM_RENDER_SCALE") == "0.85"

        cfg2.data["present_upscale"] = "fsr1"
        cfg2.data["present_sharpness"] = 50
        cfg2.data["game_upscaler"] = "linear"
        env = cfg2.build_launch_env()
        assert env.get("DM_PRESENT_UPSCALE") == "fsr1"
        assert env.get("DM_PRESENT_SHARPNESS") == "0.50"
        assert env.get("DM_UPSCALER") == "linear"
        assert "DM_UPSCALER_SHARPNESS" not in env
        cfg2.data["game_upscaler"] = "fsr1"
        cfg2.data["game_sharpness"] = 75
        env = cfg2.build_launch_env()
        assert env.get("DM_UPSCALER") == "fsr1"
        assert env.get("DM_UPSCALER_SHARPNESS") == "0.75"
        cfg2.data["present_upscale"] = "off"
        cfg2.data["present_sharpness"] = DEFAULT_PRESENT_SHARPNESS
        cfg2.data["game_upscaler"] = "game"
        cfg2.data["game_sharpness"] = DEFAULT_GAME_SHARPNESS
        cfg2.save()

        cmd = build_compile_command(repo_root, "/tmp/fake_nsp", keys="/tmp/prod.keys", jobs=4)
        assert "build_asahi_from_nsp.py" in cmd[2]
        assert "-k" in cmd and "--jobs" in cmd

        app = QApplication.instance() or QApplication([])
        apply_theme(app)
        win = MainWindow(repo_root, cfg2)
        assert win.stack.count() == 4
        assert len(win.nav_buttons) == 4
        # Global settings page: upscaler and FSR 1 sharpness save and forward.
        win.set_upscaler.setCurrentIndex(win.set_upscaler.findData("fsr1"))
        assert win.set_sharpness.isEnabled()
        win.set_sharpness.setValue(50)
        win._save_settings()
        assert cfg2.data["present_upscale"] == "fsr1"
        assert cfg2.data["present_sharpness"] == 50
        genv = cfg2.build_launch_env()
        assert genv.get("DM_PRESENT_UPSCALE") == "fsr1"
        assert genv.get("DM_PRESENT_SHARPNESS") == "0.50"
        win.set_upscaler.setCurrentIndex(win.set_upscaler.findData("off"))
        assert not win.set_sharpness.isEnabled()
        win.set_sharpness.setValue(DEFAULT_PRESENT_SHARPNESS)
        win._save_settings()
        assert "DM_PRESENT_UPSCALE" not in cfg2.build_launch_env()
        # Game's upscaler (NDSR network replacement) and its FSR 1 sharpness.
        win.set_game_upscaler.setCurrentIndex(win.set_game_upscaler.findData("fsr1"))
        assert win.set_game_sharpness.isEnabled()
        win.set_game_sharpness.setValue(75)
        win._save_settings()
        assert cfg2.data["game_upscaler"] == "fsr1"
        assert cfg2.data["game_sharpness"] == 75
        genv = cfg2.build_launch_env()
        assert genv.get("DM_UPSCALER") == "fsr1"
        assert genv.get("DM_UPSCALER_SHARPNESS") == "0.75"
        win.set_game_upscaler.setCurrentIndex(win.set_game_upscaler.findData("game"))
        assert not win.set_game_sharpness.isEnabled()
        win.set_game_sharpness.setValue(DEFAULT_GAME_SHARPNESS)
        win._save_settings()
        genv = cfg2.build_launch_env()
        assert "DM_UPSCALER" not in genv and "DM_UPSCALER_SHARPNESS" not in genv
        # Profile-only games are hidden until "Show profiles" is toggled.
        win.show_profiles.setChecked(True)
        assert len(win.cover_cards) == len(win._visible_games)
        assert win.hero.title_lbl.text() != ""
        assert win.log_frame.isHidden()

        # Test per-game profile override dialog & launch env isolation
        sample = GameEntry(
            title_id="01007EF00011E000",
            name="Breath of the Wild",
            status="Ready",
            render_base="1600x900",
        )
        dlg = GameSettingsDialog(sample, cfg2, win)
        dlg._apply_preset("30", 75)
        assert not dlg.sharpness_slider.isEnabled()
        assert not dlg.game_sharpness_slider.isEnabled()
        uidx = dlg.upscaler_combo.findData("fsr1")
        dlg.upscaler_combo.setCurrentIndex(uidx)
        dlg.sharpness_slider.setValue(50)
        assert dlg.sharpness_slider.isEnabled()
        dlg.game_upscaler_combo.setCurrentIndex(dlg.game_upscaler_combo.findData("fsr1"))
        assert dlg.game_sharpness_slider.isEnabled()
        dlg.game_sharpness_slider.setValue(75)
        dlg._save_and_accept()
        botw_env = cfg2.build_launch_env("01007EF00011E000")
        other_env = cfg2.build_launch_env("010015100B514000")
        assert botw_env.get("DM_FPS_TARGET") == "30" and botw_env.get("DM_RENDER_SCALE") == "0.75"
        assert botw_env.get("DM_PRESENT_UPSCALE") == "fsr1" and botw_env.get("DM_PRESENT_SHARPNESS") == "0.50"
        assert botw_env.get("DM_UPSCALER") == "fsr1" and botw_env.get("DM_UPSCALER_SHARPNESS") == "0.75"
        assert "DM_PRESENT_UPSCALE" not in other_env
        assert "DM_UPSCALER" not in other_env and "DM_UPSCALER_SHARPNESS" not in other_env
        assert other_env.get("DM_FPS_HOLD") == "off" and other_env.get("DM_RENDER_SCALE") == "0.85"
        win.close()
    print("nxnative_gui self-test: OK")
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="nxnative-asahi native desktop UI launcher")
    parser.add_argument("--self-test", action="store_true", help="Run headless UI and logic self-test")
    args = parser.parse_args(argv)

    repo_root = find_repo_root()
    if args.self_test:
        return run_self_test(repo_root)

    app = QApplication(sys.argv)
    app.setApplicationName(APP_NAME)
    app.setApplicationVersion(APP_VERSION)
    apply_theme(app)

    cfg = ConfigStore()
    win = MainWindow(repo_root, cfg)
    win.show()
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main())
