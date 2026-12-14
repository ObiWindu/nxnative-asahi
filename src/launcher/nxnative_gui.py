#!/usr/bin/env python3
"""nxnative-asahi native desktop UI launcher (Qt6 / PySide6).

Provides an nx2apple-style desktop experience for Asahi Linux:
- Game Library discovery, search, status badges, and one-click launching
- Game Compilation / Preparation wizard wrapping scripts/build_asahi_from_nsp.py
- Global and per-game Settings (FPS target/hold, 3D render scale, fullscreen, HDR, audio, network)
- Save backup/restore and local Switch user profile management
- Designed to run directly from the repo or packaged inside an AArch64 AppImage.
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional

from PySide6.QtCore import QProcess, QProcessEnvironment, Qt, QUrl
from PySide6.QtGui import QColor, QDesktopServices, QFont, QIcon, QTextCharFormat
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
    QMessageBox,
    QPlainTextEdit,
    QProgressBar,
    QPushButton,
    QSlider,
    QSpinBox,
    QSplitter,
    QStackedWidget,
    QTableWidget,
    QTableWidgetItem,
    QVBoxLayout,
    QWidget,
)

APP_NAME = "nxnative-asahi"
APP_VERSION = "0.2.0"

DARK_QSS = """
QMainWindow, QWidget {
    background-color: #16181d;
    color: #e6e9ef;
    font-family: "Inter", "Noto Sans", "Cantarell", sans-serif;
    font-size: 13px;
}
#sidebar {
    background-color: #111318;
    border-right: 1px solid #262a34;
}
#brandTitle {
    font-size: 17px;
    font-weight: 700;
    color: #f4f6fa;
    padding: 4px 2px;
}
#brandSub {
    font-size: 11px;
    color: #8b93a6;
}
QListWidget#navList {
    background: transparent;
    border: none;
    outline: none;
    font-size: 14px;
}
QListWidget#navList::item {
    padding: 10px 14px;
    margin: 3px 6px;
    border-radius: 8px;
    color: #b7bfcf;
}
QListWidget#navList::item:hover {
    background-color: #1e222b;
    color: #ffffff;
}
QListWidget#navList::item:selected {
    background-color: #2c5fe0;
    color: #ffffff;
    font-weight: 600;
}
QGroupBox {
    background-color: #1c1f26;
    border: 1px solid #2a2f3a;
    border-radius: 10px;
    margin-top: 12px;
    padding: 14px 12px 12px 12px;
    font-weight: 600;
}
QGroupBox::title {
    subcontrol-origin: margin;
    left: 12px;
    padding: 0 6px;
    color: #9fb4ff;
}
QLineEdit, QComboBox, QSpinBox, QPlainTextEdit {
    background-color: #121419;
    border: 1px solid #2d3340;
    border-radius: 6px;
    padding: 6px 8px;
    color: #e6e9ef;
    selection-background-color: #2c5fe0;
}
QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QPlainTextEdit:focus {
    border-color: #4c7df0;
}
QPushButton {
    background-color: #262b36;
    border: 1px solid #353c4b;
    border-radius: 7px;
    padding: 7px 14px;
    color: #eef1f7;
    font-weight: 500;
}
QPushButton:hover {
    background-color: #313847;
}
QPushButton:disabled {
    background-color: #1c1f26;
    color: #636b7d;
    border-color: #252933;
}
QPushButton#primaryBtn {
    background-color: #2c5fe0;
    border-color: #3a6df0;
    color: #ffffff;
    font-weight: 600;
}
QPushButton#primaryBtn:hover {
    background-color: #3a6df0;
}
QPushButton#dangerBtn {
    background-color: #b5343c;
    border-color: #cc3f48;
    color: #ffffff;
    font-weight: 600;
}
QPushButton#dangerBtn:hover {
    background-color: #cc3f48;
}
QTableWidget {
    background-color: #1a1d24;
    alternate-background-color: #1e222b;
    border: 1px solid #2a2f3a;
    border-radius: 8px;
    gridline-color: #262b36;
    selection-background-color: #26489e;
}
QHeaderView::section {
    background-color: #14171d;
    color: #9aa3b5;
    padding: 7px 10px;
    border: none;
    border-bottom: 1px solid #2a2f3a;
    font-weight: 600;
}
QProgressBar {
    background-color: #121419;
    border: 1px solid #2d3340;
    border-radius: 6px;
    text-align: center;
    height: 20px;
}
QProgressBar::chunk {
    background-color: #2c5fe0;
    border-radius: 5px;
}
"""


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
        "fullscreen": False,
        "audio_mute": False,
        "hdr": False,
        "network": "off",          # "off", "lan", "online"
        "library_dirs": [],
        "runtime_dir": "",
        "keys_path": "",
        "extra_env": "",
        "per_game": {},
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
        # Check root itself, 1-level children, and 2-level children (*/*_build)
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
                    notes="Supported profile — use Compile / Import to prepare your NSP/NUP.",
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


class GameSettingsDialog(QDialog):
    """Per-game settings & profile override editor opened from the Library."""

    def __init__(self, game: GameEntry, cfg: ConfigStore, parent: Optional[QWidget] = None) -> None:
        super().__init__(parent)
        self.game = game
        self.cfg = cfg
        self.setWindowTitle(f"Game Settings — {game.name}")
        self.resize(560, 480)

        per_game = cfg.data.get("per_game", {})
        existing = per_game.get(game.title_id) if isinstance(per_game, dict) else None
        has_custom = isinstance(existing, dict) and bool(existing)
        initial = dict(cfg.data)
        if has_custom:
            initial.update(existing)

        vbox = QVBoxLayout(self)
        vbox.setSpacing(10)

        info = QLabel(
            f"<b>{game.name}</b>  <span style='color:#8b93a6;'>({game.title_id})</span><br>"
            f"<span style='color:#8b93a6;'>Status: {game.status}"
            + (f" • Base 3D: {game.render_base}" if game.render_base else "")
            + (f" • Build: {game.version}" if game.version else "")
            + "</span>"
        )
        vbox.addWidget(info)

        self.use_custom = QCheckBox("Use custom per-game profile (overrides Global Settings)")
        self.use_custom.setChecked(has_custom)
        self.use_custom.toggled.connect(self._on_toggle_custom)
        vbox.addWidget(self.use_custom)

        # Quick presets
        presets = QHBoxLayout()
        p_bal = QPushButton("60 FPS Balanced (85%)")
        p_bal.clicked.connect(lambda: self._apply_preset("uncapped", 85))
        p_qual = QPushButton("Max Quality (100%)")
        p_qual.clicked.connect(lambda: self._apply_preset("60", 100))
        p_bat = QPushButton("30 FPS Battery")
        p_bat.clicked.connect(lambda: self._apply_preset("30", 100))
        p_rst = QPushButton("Reset to Global")
        p_rst.clicked.connect(self._reset_to_global)
        for b in (p_bal, p_qual, p_bat, p_rst):
            presets.addWidget(b)
        vbox.addLayout(presets)

        self.form_box = QGroupBox("Per-Game Overrides")
        form = QFormLayout(self.form_box)

        self.fps_combo = QComboBox()
        self.fps_combo.addItem("60 FPS (default)", "60")
        self.fps_combo.addItem("30 FPS (power saver)", "30")
        self.fps_combo.addItem("Uncapped (DM_FPS_HOLD=off)", "uncapped")
        idx = self.fps_combo.findData(initial.get("fps_mode", "60"))
        self.fps_combo.setCurrentIndex(idx if idx >= 0 else 0)
        self.fps_combo.currentIndexChanged.connect(self._update_preview)
        form.addRow("Frame Rate:", self.fps_combo)

        scale_row = QHBoxLayout()
        self.scale_slider = QSlider(Qt.Orientation.Horizontal)
        self.scale_slider.setRange(50, 100)
        self.scale_slider.setSingleStep(5)
        self.scale_slider.setValue(int(initial.get("render_scale", 100)))
        self.scale_lbl = QLabel(format_scale_label(self.scale_slider.value(), game.render_base))
        self.scale_slider.valueChanged.connect(self._on_scale_changed)
        scale_row.addWidget(self.scale_slider, 1)
        scale_row.addWidget(self.scale_lbl)
        form.addRow("3D Render Scale:", scale_row)

        self.fullscreen_cb = QCheckBox("Start in Fullscreen (DM_FULLSCREEN=1)")
        self.fullscreen_cb.setChecked(bool(initial.get("fullscreen", False)))
        self.fullscreen_cb.toggled.connect(self._update_preview)
        form.addRow("", self.fullscreen_cb)

        self.hdr_cb = QCheckBox("Enable HDR PQ Output (DM_HDR=on)")
        self.hdr_cb.setChecked(bool(initial.get("hdr", False)))
        self.hdr_cb.toggled.connect(self._update_preview)
        form.addRow("", self.hdr_cb)

        self.mute_cb = QCheckBox("Mute Audio (DM_AUDIO_MUTE=1)")
        self.mute_cb.setChecked(bool(initial.get("audio_mute", False)))
        self.mute_cb.toggled.connect(self._update_preview)
        form.addRow("", self.mute_cb)

        self.net_combo = QComboBox()
        self.net_combo.addItems(["off", "lan", "online"])
        nidx = self.net_combo.findText(initial.get("network", "off"))
        self.net_combo.setCurrentIndex(nidx if nidx >= 0 else 0)
        self.net_combo.currentIndexChanged.connect(self._update_preview)
        form.addRow("Network Mode:", self.net_combo)

        self.extra_env = QLineEdit(str(initial.get("extra_env", "")))
        self.extra_env.setPlaceholderText("e.g. NX_VK_PROF=1 DM_LAN_PEERS=192.168.1.50")
        self.extra_env.textChanged.connect(self._update_preview)
        form.addRow("Extra Env Vars:", self.extra_env)
        vbox.addWidget(self.form_box)

        self.env_preview = QLabel("")
        self.env_preview.setWordWrap(True)
        self.env_preview.setStyleSheet("color: #9aa3b5; font-family: Monospace; font-size: 11px;")
        vbox.addWidget(self.env_preview)

        btns = QDialogButtonBox(
            QDialogButtonBox.StandardButton.Save | QDialogButtonBox.StandardButton.Cancel
        )
        btns.accepted.connect(self._save_and_accept)
        btns.rejected.connect(self.reject)
        vbox.addWidget(btns)

        self._on_toggle_custom(has_custom)
        self._update_preview()

    def _on_toggle_custom(self, enabled: bool) -> None:
        self.form_box.setEnabled(enabled)
        self._update_preview()

    def _on_scale_changed(self, value: int) -> None:
        self.scale_lbl.setText(format_scale_label(value, self.game.render_base))
        self._update_preview()

    def _apply_preset(self, fps_mode: str, scale: int) -> None:
        self.use_custom.setChecked(True)
        idx = self.fps_combo.findData(fps_mode)
        if idx >= 0:
            self.fps_combo.setCurrentIndex(idx)
        self.scale_slider.setValue(scale)
        self._update_preview()

    def _reset_to_global(self) -> None:
        self.use_custom.setChecked(False)
        d = self.cfg.data
        idx = self.fps_combo.findData(d.get("fps_mode", "60"))
        self.fps_combo.setCurrentIndex(idx if idx >= 0 else 0)
        self.scale_slider.setValue(int(d.get("render_scale", 100)))
        self.fullscreen_cb.setChecked(bool(d.get("fullscreen", False)))
        self.hdr_cb.setChecked(bool(d.get("hdr", False)))
        self.mute_cb.setChecked(bool(d.get("audio_mute", False)))
        nidx = self.net_combo.findText(d.get("network", "off"))
        self.net_combo.setCurrentIndex(nidx if nidx >= 0 else 0)
        self.extra_env.setText(str(d.get("extra_env", "")))
        self._update_preview()

    def current_override(self) -> Optional[dict]:
        if not self.use_custom.isChecked():
            return None
        return {
            "fps_mode": self.fps_combo.currentData(),
            "render_scale": self.scale_slider.value(),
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
        self.game_proc: Optional[QProcess] = None
        self.compile_proc: Optional[QProcess] = None

        self.setWindowTitle(f"{APP_NAME} — Asahi Linux Launcher")
        self.resize(1120, 740)
        self._build_ui()
        self.refresh_library()
        self.refresh_saves_and_users()

    def _build_ui(self) -> None:
        root = QWidget()
        self.setCentralWidget(root)
        hbox = QHBoxLayout(root)
        hbox.setContentsMargins(0, 0, 0, 0)
        hbox.setSpacing(0)

        # Sidebar
        sidebar = QFrame()
        sidebar.setObjectName("sidebar")
        sidebar.setFixedWidth(220)
        sbox = QVBoxLayout(sidebar)
        sbox.setContentsMargins(12, 16, 12, 14)
        sbox.setSpacing(6)

        title = QLabel("nxnative-asahi")
        title.setObjectName("brandTitle")
        sub = QLabel(f"Asahi Linux • v{APP_VERSION}")
        sub.setObjectName("brandSub")
        sbox.addWidget(title)
        sbox.addWidget(sub)
        sbox.addSpacing(12)

        self.nav = QListWidget()
        self.nav.setObjectName("navList")
        for label in ("Library", "Compile / Import", "Settings", "Saves & Users"):
            self.nav.addItem(QListWidgetItem(label))
        self.nav.setCurrentRow(0)
        self.nav.currentRowChanged.connect(self._on_nav)
        sbox.addWidget(self.nav, 1)

        self.status_badge = QLabel("Ready")
        self.status_badge.setObjectName("brandSub")
        self.status_badge.setWordWrap(True)
        sbox.addWidget(self.status_badge)
        hbox.addWidget(sidebar)

        # Main stack
        self.stack = QStackedWidget()
        self.stack.addWidget(self._build_library_page())
        self.stack.addWidget(self._build_compile_page())
        self.stack.addWidget(self._build_settings_page())
        self.stack.addWidget(self._build_saves_users_page())
        hbox.addWidget(self.stack, 1)

    def _on_nav(self, idx: int) -> None:
        self.stack.setCurrentIndex(idx)
        if idx == 3:
            self.refresh_saves_and_users()

    # ---- Page 1: Library ----
    def _build_library_page(self) -> QWidget:
        page = QWidget()
        vbox = QVBoxLayout(page)
        vbox.setContentsMargins(20, 18, 20, 16)
        vbox.setSpacing(12)

        top = QHBoxLayout()
        hdr = QLabel("Game Library")
        hdr.setStyleSheet("font-size: 20px; font-weight: 700;")
        top.addWidget(hdr)
        top.addStretch()

        self.search_box = QLineEdit()
        self.search_box.setPlaceholderText("Filter by title or Title ID...")
        self.search_box.setFixedWidth(250)
        self.search_box.textChanged.connect(self._apply_library_filter)
        top.addWidget(self.search_box)

        self.filter_combo = QComboBox()
        self.filter_combo.addItems(["Prepared Games", "All (incl. Profiles)"])
        self.filter_combo.currentIndexChanged.connect(self._apply_library_filter)
        top.addWidget(self.filter_combo)

        refresh_btn = QPushButton("Refresh")
        refresh_btn.clicked.connect(self.refresh_library)
        top.addWidget(refresh_btn)
        vbox.addLayout(top)

        splitter = QSplitter(Qt.Orientation.Vertical)

        self.game_table = QTableWidget(0, 5)
        self.game_table.setHorizontalHeaderLabels(["Game", "Title ID", "Status", "Profile", "Build"])
        self.game_table.setSelectionBehavior(QTableWidget.SelectionBehavior.SelectRows)
        self.game_table.setSelectionMode(QTableWidget.SelectionMode.SingleSelection)
        self.game_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.game_table.setAlternatingRowColors(True)
        self.game_table.verticalHeader().setVisible(False)
        hdr_view = self.game_table.horizontalHeader()
        hdr_view.setSectionResizeMode(0, QHeaderView.ResizeMode.Stretch)
        hdr_view.setSectionResizeMode(1, QHeaderView.ResizeMode.ResizeToContents)
        hdr_view.setSectionResizeMode(2, QHeaderView.ResizeMode.ResizeToContents)
        hdr_view.setSectionResizeMode(3, QHeaderView.ResizeMode.ResizeToContents)
        hdr_view.setSectionResizeMode(4, QHeaderView.ResizeMode.ResizeToContents)
        self.game_table.itemSelectionChanged.connect(self._update_library_buttons)
        self.game_table.doubleClicked.connect(self._launch_selected)
        splitter.addWidget(self.game_table)

        console_box = QGroupBox("Game Output")
        cbox = QVBoxLayout(console_box)
        self.game_console = QPlainTextEdit()
        self.game_console.setReadOnly(True)
        self.game_console.setMaximumBlockCount(4000)
        self.game_console.setFont(QFont("Monospace", 10))
        cbox.addWidget(self.game_console)
        splitter.addWidget(console_box)
        splitter.setSizes([420, 170])
        vbox.addWidget(splitter, 1)

        actions = QHBoxLayout()
        self.launch_btn = QPushButton("Launch Game")
        self.launch_btn.setObjectName("primaryBtn")
        self.launch_btn.clicked.connect(self._launch_selected)
        actions.addWidget(self.launch_btn)

        self.stop_game_btn = QPushButton("Stop")
        self.stop_game_btn.setObjectName("dangerBtn")
        self.stop_game_btn.setEnabled(False)
        self.stop_game_btn.clicked.connect(self._stop_game)
        actions.addWidget(self.stop_game_btn)

        self.game_settings_btn = QPushButton("Game Settings...")
        self.game_settings_btn.clicked.connect(self._open_game_settings)
        actions.addWidget(self.game_settings_btn)

        self.open_dir_btn = QPushButton("Open Build Folder")
        self.open_dir_btn.clicked.connect(self._open_selected_dir)
        actions.addWidget(self.open_dir_btn)

        self.import_shortcut_btn = QPushButton("Import / Compile New Game...")
        self.import_shortcut_btn.clicked.connect(lambda: self.nav.setCurrentRow(1))
        actions.addWidget(self.import_shortcut_btn)
        actions.addStretch()
        vbox.addLayout(actions)
        return page

    def refresh_library(self) -> None:
        self.games = discover_games(self.repo_root, self.cfg.data.get("library_dirs", []))
        self._apply_library_filter()

    def _apply_library_filter(self) -> None:
        q = self.search_box.text().strip().lower()
        show_profiles = self.filter_combo.currentIndex() == 1
        visible = []
        for g in self.games:
            if not show_profiles and g.status == "Profile Only":
                continue
            if q and q not in g.name.lower() and q not in g.title_id.lower():
                continue
            visible.append(g)
        self._visible_games = visible

        self.game_table.setRowCount(len(visible))
        per_game = self.cfg.data.get("per_game", {})
        for row, g in enumerate(visible):
            self.game_table.setItem(row, 0, QTableWidgetItem(g.name))
            self.game_table.setItem(row, 1, QTableWidgetItem(g.title_id))
            st_item = QTableWidgetItem(g.status)
            if g.status == "Ready":
                st_item.setForeground(QColor("#5bd68a"))
            elif g.status == "Profile Only":
                st_item.setForeground(QColor("#8b93a6"))
            else:
                st_item.setForeground(QColor("#f2b84b"))
            self.game_table.setItem(row, 2, st_item)

            ov = per_game.get(g.title_id) if isinstance(per_game, dict) else None
            if isinstance(ov, dict) and ov:
                fps_tag = "Uncapped" if ov.get("fps_mode") == "uncapped" else f"{ov.get('fps_mode', '60')} FPS"
                sc_tag = f"{int(ov.get('render_scale', 100))}%"
                prof_item = QTableWidgetItem(f"Custom ({fps_tag}, {sc_tag})")
                prof_item.setForeground(QColor("#8fb2ff"))
            else:
                prof_item = QTableWidgetItem("Global")
                prof_item.setForeground(QColor("#8b93a6"))
            self.game_table.setItem(row, 3, prof_item)
            self.game_table.setItem(row, 4, QTableWidgetItem(g.version or "—"))

        if visible:
            self.game_table.selectRow(0)
        self._update_library_buttons()
        ready_n = sum(1 for g in self.games if g.status == "Ready")
        self.status_badge.setText(f"{ready_n} game(s) ready • {len(self.games)} total")

    def _selected_game(self) -> Optional[GameEntry]:
        row = self.game_table.currentRow()
        if 0 <= row < len(getattr(self, "_visible_games", [])):
            return self._visible_games[row]
        return None

    def _update_library_buttons(self) -> None:
        g = self._selected_game()
        running = self.game_proc is not None and self.game_proc.state() != QProcess.ProcessState.NotRunning
        self.launch_btn.setEnabled(bool(g and g.status == "Ready" and not running))
        self.stop_game_btn.setEnabled(running)
        self.game_settings_btn.setEnabled(g is not None)
        self.open_dir_btn.setEnabled(bool(g and g.build_dir and g.build_dir.is_dir()))

    def _open_game_settings(self) -> None:
        g = self._selected_game()
        if not g:
            return
        dlg = GameSettingsDialog(g, self.cfg, self)
        if dlg.exec() == QDialog.DialogCode.Accepted:
            self._apply_library_filter()
            self.status_badge.setText(f"Updated profile for {g.name}.")

    def _launch_selected(self) -> None:
        g = self._selected_game()
        if not g or g.status != "Ready" or not g.run_script:
            return
        self.game_console.clear()
        self.game_console.appendPlainText(f"Launching {g.name} ({g.title_id})...")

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
        g = self._selected_game()
        if g and g.build_dir and g.build_dir.is_dir():
            QDesktopServices.openUrl(QUrl.fromLocalFile(str(g.build_dir)))

    # ---- Page 2: Compile / Import ----
    def _build_compile_page(self) -> QWidget:
        page = QWidget()
        vbox = QVBoxLayout(page)
        vbox.setContentsMargins(20, 18, 20, 16)
        vbox.setSpacing(12)

        hdr = QLabel("Compile / Import Switch Game")
        hdr.setStyleSheet("font-size: 20px; font-weight: 700;")
        vbox.addWidget(hdr)

        form_box = QGroupBox("Game Source & Build Options")
        form = QFormLayout(form_box)
        form.setSpacing(10)

        # Source path
        src_row = QHBoxLayout()
        self.comp_source = QLineEdit()
        self.comp_source.setPlaceholderText("Folder of NSPs, .nup container, or dump folder (base/, updates/, dlc/)")
        src_dir_btn = QPushButton("Folder...")
        src_dir_btn.clicked.connect(lambda: self._pick_dir(self.comp_source, "Select NSP / Dump Folder"))
        src_file_btn = QPushButton("File...")
        src_file_btn.clicked.connect(lambda: self._pick_file(self.comp_source, "Select .nup / .nsp", "Switch Packages (*.nup *.nsp);;All Files (*)"))
        src_row.addWidget(self.comp_source, 1)
        src_row.addWidget(src_dir_btn)
        src_row.addWidget(src_file_btn)
        form.addRow("Game Source:", src_row)

        # Keys path
        keys_row = QHBoxLayout()
        self.comp_keys = QLineEdit()
        default_keys = self.cfg.data.get("keys_path") or (
            str(Path.home() / ".switch" / "prod.keys") if (Path.home() / ".switch" / "prod.keys").is_file() else ""
        )
        self.comp_keys.setText(default_keys)
        self.comp_keys.setPlaceholderText("Path to prod.keys (required for NSPs; optional for .nup/dump)")
        keys_btn = QPushButton("Browse...")
        keys_btn.clicked.connect(lambda: self._pick_file(self.comp_keys, "Select prod.keys", "Keys (*.keys);;All Files (*)"))
        keys_row.addWidget(self.comp_keys, 1)
        keys_row.addWidget(keys_btn)
        form.addRow("prod.keys:", keys_row)

        # Output / work dir
        work_row = QHBoxLayout()
        self.comp_work = QLineEdit()
        self.comp_work.setPlaceholderText("Optional: defaults to <source>/<title_id>_build")
        work_btn = QPushButton("Folder...")
        work_btn.clicked.connect(lambda: self._pick_dir(self.comp_work, "Select Output Build Directory"))
        work_row.addWidget(self.comp_work, 1)
        work_row.addWidget(work_btn)
        form.addRow("Output Folder:", work_row)

        # Options row
        opt_row = QHBoxLayout()
        self.comp_tid = QLineEdit()
        self.comp_tid.setPlaceholderText("Auto-detect Title ID")
        self.comp_tid.setFixedWidth(180)
        self.comp_jobs = QSpinBox()
        self.comp_jobs.setRange(0, max(1, os.cpu_count() or 8))
        self.comp_jobs.setValue(0)
        self.comp_jobs.setSpecialValueText("Auto")
        self.comp_skip_shaders = QCheckBox("Skip Shaders")
        self.comp_skip_host = QCheckBox("Skip Host Build")
        opt_row.addWidget(QLabel("Title ID:"))
        opt_row.addWidget(self.comp_tid)
        opt_row.addSpacing(12)
        opt_row.addWidget(QLabel("Workers:"))
        opt_row.addWidget(self.comp_jobs)
        opt_row.addSpacing(12)
        opt_row.addWidget(self.comp_skip_shaders)
        opt_row.addWidget(self.comp_skip_host)
        opt_row.addStretch()
        form.addRow("Options:", opt_row)
        vbox.addWidget(form_box)

        # Progress + controls
        ctrl = QHBoxLayout()
        self.compile_btn = QPushButton("Compile Game for Asahi Linux")
        self.compile_btn.setObjectName("primaryBtn")
        self.compile_btn.clicked.connect(self._start_compile)
        self.cancel_compile_btn = QPushButton("Cancel")
        self.cancel_compile_btn.setObjectName("dangerBtn")
        self.cancel_compile_btn.setEnabled(False)
        self.cancel_compile_btn.clicked.connect(self._cancel_compile)
        ctrl.addWidget(self.compile_btn)
        ctrl.addWidget(self.cancel_compile_btn)
        ctrl.addStretch()
        vbox.addLayout(ctrl)

        self.compile_stage = QLabel("Idle — select a game source to begin.")
        self.compile_progress = QProgressBar()
        self.compile_progress.setRange(0, 100)
        self.compile_progress.setValue(0)
        vbox.addWidget(self.compile_stage)
        vbox.addWidget(self.compile_progress)

        log_box = QGroupBox("Compilation Log")
        lbox = QVBoxLayout(log_box)
        self.compile_log = QPlainTextEdit()
        self.compile_log.setReadOnly(True)
        self.compile_log.setFont(QFont("Monospace", 10))
        lbox.addWidget(self.compile_log)
        vbox.addWidget(log_box, 1)
        return page

    def _start_compile(self) -> None:
        source = self.comp_source.text().strip()
        if not source or not Path(source).exists():
            QMessageBox.warning(self, "Missing Source", "Please choose an existing NSP folder, .nup file, or dump directory.")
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
        self.compile_progress.setRange(0, 0)  # indeterminate until stages report
        self.compile_stage.setText("Starting build_asahi_from_nsp.py...")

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
            ("extract", 20, "Extracting NSP / RomFS..."),
            ("patch_nso", 40, "Rewriting AArch64 NSO modules..."),
            ("shader_split", 55, "Splitting shaders..."),
            ("dmsh_build", 75, "Compiling SPIR-V shaders..."),
            ("build_asahi", 90, "Building per-profile Asahi host runtime..."),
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
            self.compile_stage.setText("Compilation complete! Library refreshed.")
            src_parent = str(Path(self.comp_source.text().strip()).resolve().parent)
            if src_parent not in self.cfg.data["library_dirs"]:
                self.cfg.data["library_dirs"].append(src_parent)
                self.cfg.save()
                self._sync_settings_ui()
            self.refresh_library()
        else:
            self.compile_stage.setText(f"Compilation failed (exit code {code}). See log below.")

    # ---- Page 3: Settings ----
    def _build_settings_page(self) -> QWidget:
        page = QWidget()
        vbox = QVBoxLayout(page)
        vbox.setContentsMargins(20, 18, 20, 16)
        vbox.setSpacing(12)

        hdr = QLabel("Settings")
        hdr.setStyleSheet("font-size: 20px; font-weight: 700;")
        vbox.addWidget(hdr)

        gfx_box = QGroupBox("Graphics, Performance & Audio")
        gform = QFormLayout(gfx_box)

        self.set_fps = QComboBox()
        self.set_fps.addItem("60 FPS (default)", "60")
        self.set_fps.addItem("30 FPS (power saver)", "30")
        self.set_fps.addItem("Uncapped (DM_FPS_HOLD=off)", "uncapped")
        gform.addRow("Frame Rate:", self.set_fps)

        scale_row = QHBoxLayout()
        self.set_scale = QSlider(Qt.Orientation.Horizontal)
        self.set_scale.setRange(50, 100)
        self.set_scale.setSingleStep(5)
        self.set_scale_lbl = QLabel("100%")
        self.set_scale.valueChanged.connect(lambda v: self.set_scale_lbl.setText(f"{v}%"))
        scale_row.addWidget(self.set_scale, 1)
        scale_row.addWidget(self.set_scale_lbl)
        gform.addRow("3D Render Scale:", scale_row)

        self.set_fullscreen = QCheckBox("Start games in Fullscreen (DM_FULLSCREEN=1)")
        self.set_hdr = QCheckBox("Enable HDR PQ Output (DM_HDR=on)")
        self.set_mute = QCheckBox("Mute Audio (DM_AUDIO_MUTE=1)")
        gform.addRow("", self.set_fullscreen)
        gform.addRow("", self.set_hdr)
        gform.addRow("", self.set_mute)

        self.set_net = QComboBox()
        self.set_net.addItems(["off", "lan", "online"])
        gform.addRow("Network Mode:", self.set_net)

        self.set_extra_env = QLineEdit()
        self.set_extra_env.setPlaceholderText("e.g. NX_VK_PROF=1 DM_LAN_PEERS=192.168.1.50")
        gform.addRow("Extra Env Vars:", self.set_extra_env)
        vbox.addWidget(gfx_box)

        lib_box = QGroupBox("Library Folders")
        lbox = QVBoxLayout(lib_box)
        self.lib_list = QListWidget()
        self.lib_list.setMaximumHeight(110)
        lbox.addWidget(self.lib_list)
        lbtns = QHBoxLayout()
        add_dir = QPushButton("Add Folder...")
        add_dir.clicked.connect(self._add_library_dir)
        rem_dir = QPushButton("Remove Selected")
        rem_dir.clicked.connect(self._remove_library_dir)
        lbtns.addWidget(add_dir)
        lbtns.addWidget(rem_dir)
        lbtns.addStretch()
        lbox.addLayout(lbtns)
        vbox.addWidget(lib_box)

        btns = QHBoxLayout()
        save_btn = QPushButton("Save Settings")
        save_btn.setObjectName("primaryBtn")
        save_btn.clicked.connect(self._save_settings)
        reset_btn = QPushButton("Reset Defaults")
        reset_btn.clicked.connect(self._reset_settings)
        btns.addWidget(save_btn)
        btns.addWidget(reset_btn)
        btns.addStretch()
        vbox.addLayout(btns)
        vbox.addStretch()

        self._sync_settings_ui()
        return page

    def _sync_settings_ui(self) -> None:
        d = self.cfg.data
        idx = self.set_fps.findData(d.get("fps_mode", "60"))
        self.set_fps.setCurrentIndex(idx if idx >= 0 else 0)
        self.set_scale.setValue(int(d.get("render_scale", 100)))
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
        self.cfg.data["fullscreen"] = self.set_fullscreen.isChecked()
        self.cfg.data["hdr"] = self.set_hdr.isChecked()
        self.cfg.data["audio_mute"] = self.set_mute.isChecked()
        self.cfg.data["network"] = self.set_net.currentText()
        self.cfg.data["extra_env"] = self.set_extra_env.text().strip()
        self.cfg.save()
        self.status_badge.setText("Settings saved.")

    def _reset_settings(self) -> None:
        self.cfg.data = default_settings()
        self.cfg.save()
        self._sync_settings_ui()
        self.status_badge.setText("Settings reset to defaults.")

    # ---- Page 4: Saves & Users ----
    def _build_saves_users_page(self) -> QWidget:
        page = QWidget()
        vbox = QVBoxLayout(page)
        vbox.setContentsMargins(20, 18, 20, 16)
        vbox.setSpacing(12)

        hdr = QLabel("Saves & Local Users")
        hdr.setStyleSheet("font-size: 20px; font-weight: 700;")
        vbox.addWidget(hdr)

        saves_box = QGroupBox("Game Saves")
        sv = QVBoxLayout(saves_box)
        self.saves_table = QTableWidget(0, 3)
        self.saves_table.setHorizontalHeaderLabels(["Game", "Save Folder", "Size"])
        self.saves_table.setSelectionBehavior(QTableWidget.SelectionBehavior.SelectRows)
        self.saves_table.setEditTriggers(QTableWidget.EditTrigger.NoEditTriggers)
        self.saves_table.verticalHeader().setVisible(False)
        shdr = self.saves_table.horizontalHeader()
        shdr.setSectionResizeMode(0, QHeaderView.ResizeMode.ResizeToContents)
        shdr.setSectionResizeMode(1, QHeaderView.ResizeMode.Stretch)
        shdr.setSectionResizeMode(2, QHeaderView.ResizeMode.ResizeToContents)
        sv.addWidget(self.saves_table)

        sbtns = QHBoxLayout()
        bkp_btn = QPushButton("Backup Save (.tar.gz)")
        bkp_btn.setObjectName("primaryBtn")
        bkp_btn.clicked.connect(self._backup_selected_save)
        rst_btn = QPushButton("Restore Backup...")
        rst_btn.clicked.connect(self._restore_selected_save)
        open_s = QPushButton("Open Save Folder")
        open_s.clicked.connect(self._open_selected_save)
        sbtns.addWidget(bkp_btn)
        sbtns.addWidget(rst_btn)
        sbtns.addWidget(open_s)
        sbtns.addStretch()
        sv.addLayout(sbtns)
        vbox.addWidget(saves_box, 1)

        users_box = QGroupBox("Local Switch Users (~/.local/share/nxnative/users)")
        uv = QVBoxLayout(users_box)
        self.users_list = QListWidget()
        self.users_list.setMaximumHeight(130)
        uv.addWidget(self.users_list)
        ubtns = QHBoxLayout()
        add_u = QPushButton("Add User")
        add_u.clicked.connect(self._add_user)
        ren_u = QPushButton("Rename")
        ren_u.clicked.connect(self._rename_user)
        del_u = QPushButton("Delete")
        del_u.clicked.connect(self._delete_user)
        ubtns.addWidget(add_u)
        ubtns.addWidget(ren_u)
        ubtns.addWidget(del_u)
        ubtns.addStretch()
        uv.addLayout(ubtns)
        vbox.addWidget(users_box)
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
        QMessageBox.information(self, "Backup Created", f"Saved backup to:\n{out}")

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
        QMessageBox.information(self, "Save Restored", f"Restored save for {g.name}.")

    def _open_selected_save(self) -> None:
        g = self._selected_save_game()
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
            QMessageBox.information(self, "Cannot Delete", "At least one local user must exist.")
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

        cmd = build_compile_command(repo_root, "/tmp/fake_nsp", keys="/tmp/prod.keys", jobs=4)
        assert "build_asahi_from_nsp.py" in cmd[2]
        assert "-k" in cmd and "--jobs" in cmd

        app = QApplication.instance() or QApplication([])
        app.setStyleSheet(DARK_QSS)
        win = MainWindow(repo_root, cfg2)
        assert win.game_table.columnCount() == 5

        # Test per-game profile override dialog & launch env isolation
        sample = GameEntry(
            title_id="01007EF00011E000",
            name="Breath of the Wild",
            status="Ready",
            render_base="1600x900",
        )
        dlg = GameSettingsDialog(sample, cfg2, win)
        dlg._apply_preset("30", 75)
        dlg._save_and_accept()
        botw_env = cfg2.build_launch_env("01007EF00011E000")
        other_env = cfg2.build_launch_env("010015100B514000")
        assert botw_env.get("DM_FPS_TARGET") == "30" and botw_env.get("DM_RENDER_SCALE") == "0.75"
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
    app.setStyleSheet(DARK_QSS)

    cfg = ConfigStore()
    win = MainWindow(repo_root, cfg)
    win.show()
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main())
