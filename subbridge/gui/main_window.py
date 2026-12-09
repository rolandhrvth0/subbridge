from __future__ import annotations

import logging
import time
import threading
from html import escape

from PySide6.QtCore import QSize, Qt, QTimer, QUrl
from PySide6.QtGui import QDesktopServices, QGuiApplication, QIcon
from PySide6.QtWidgets import (QApplication, QCheckBox, QComboBox, QFrame, QGridLayout, QHBoxLayout, QInputDialog, QLabel,
                               QScrollArea,
                               QLineEdit, QMainWindow, QMenu, QMessageBox, QProgressBar, QPushButton,
                               QSizePolicy, QToolButton, QVBoxLayout, QWidget)

from .. import telemetry
from ..branding import APP_NAME, VERSION
from ..capture import CaptureError, create_backend
from ..config import AppSettings, Profile
from ..engine import Callbacks, Engine
from ..i18n import set_language, tr
from ..paths import resource_dir
from ..server.net import lan_ip
from ..server.server import SubtitleServer
from ..translate.argos import PRECISE, download_model, download_precise, installed_models, precise_installed
from ..translate.registry import ONLINE
from . import theme
from .bridge import Bridge
from .help import HelpDialog
from .overlay import OverlayManager
from .settings_dialog import SettingsDialog
from .icons import icon
from .sources import best_source, list_sources
from .settings_dialog import LANGS
from .widgets import Card, FeatureTile, PreviewWidget, QrWidget, RegionSelector

ERR_KEYS = {"minimized": "err_minimized", "window_gone": "err_window_gone", "black": "err_black"}


class MainWindow(QMainWindow):
    def __init__(self, settings: AppSettings):
        super().__init__()
        self.settings = settings
        set_language(settings.language)
        self.profile = settings.profile()
        self.bridge = Bridge()
        from ..capture.device import DeviceCapture, MultiCapture
        self.devices = DeviceCapture()
        try:
            platform_capture = create_backend()
            self._capture_error = ""
        except CaptureError as e:          # e.g. no X display: capture cards and the phone still work
            from ..capture.base import CaptureSource
            platform_capture, self._capture_error = CaptureSource(), str(e)
        self.capture = MultiCapture(platform_capture, self.devices)
        self.gameview = None
        self.server = self._make_server()
        from ..server.discovery import Announcer
        self.announcer = Announcer()
        self.engine = Engine(settings, self.capture, Callbacks(
            status=lambda s, m="", c="": self.bridge.status.emit(s, m, c),
            preview=lambda img, boxes: self.bridge.preview.emit(img, boxes),
            subtitle=self._on_engine_subtitle,
            stats=lambda d: self.bridge.stats.emit(d),
            overlay=lambda boxes: self.bridge.overlay.emit(boxes),
            phone=self._on_engine_phone,
            vit=lambda url: self.bridge.vit.emit(url)))
        self._vit_overlay = None
        self.overlay = OverlayManager()
        from .phonepanel import PhonePanel
        self.phone_panel = PhonePanel()
        self.sources: list[dict] = []
        self.setWindowTitle(APP_NAME)
        self.setWindowIcon(QIcon(str(resource_dir() / "server" / "web" / "icon-512.png")))
        self.resize(1200, 880)
        self.setMinimumSize(1000, 800)
        self._build()
        self._connect()
        self.apply_theme()
        if not self.server.start():
            self._show_alert(tr("err_port", e=self.server.error), "network")
        else:
            self._announce()
        self.refresh_sources(select_saved=True)
        if self._capture_error:
            self._show_alert(self._capture_error)
        self._update_phone()
        from ..remote import Remote
        self.remote = Remote(on_change=lambda: self.bridge.feed.emit())
        from ..updater import Updater
        self.updater = Updater(self.remote, on_ready=lambda: self.bridge.feed.emit())
        if settings.online_feed:
            self.remote.start()
        self._on_feed()
        self._fill_profiles()
        self._update_translator()
        self._preview_timer = QTimer(self, interval=700, timeout=self._idle_preview)
        self._preview_timer.start()
        self._autostart_pending = False
        self._sources_timer = QTimer(self, interval=3000, timeout=self._auto_refresh)
        self._sources_timer.start()
        self._stats_timer = QTimer(self, interval=600_000, timeout=telemetry.stats.tick)
        self._stats_timer.start()
        QTimer.singleShot(5000, self._stats_gpu)
        self.btn_start.setFocus()

    # ------------------------------------------------------------------ layout
    def _build(self):
        """Apple-style window: sidebar (game chip + pages) and one page at a time. Every widget the logic uses keeps
        its old name, so behaviour did not change – only the arrangement and the look."""
        from .apple import GameBadge, GameTile, Group, GroupRow, RailButton, section
        from PySide6.QtWidgets import QButtonGroup, QStackedWidget
        root = QWidget(objectName="root")
        self.setCentralWidget(root)
        shell = QHBoxLayout(root)
        shell.setContentsMargins(0, 0, 0, 0)
        shell.setSpacing(0)

        # ---------------------------------------------------------------- rail (2.0: slim icon rail)
        side = QFrame(objectName="rail")
        side.setFixedWidth(86)
        sl = QVBoxLayout(side)
        sl.setContentsMargins(8, 16, 8, 14)
        sl.setSpacing(4)
        logo = QLabel(alignment=Qt.AlignCenter)
        logo.setPixmap(QIcon(str(resource_dir() / "server" / "web" / "icon-192.png")).pixmap(30, 30))
        logo.setToolTip(f"{APP_NAME} {VERSION}")
        sl.addWidget(logo)
        sl.addSpacing(16)
        self.nav = {}
        self._navgroup = QButtonGroup(self)
        for key, ic in (("home", "home"), ("source", "monitor"), ("view", "video"), ("phone", "phone"),
                        ("translate", "languages")):
            b = RailButton(ic, tr(f"rail_{key}"))
            b.setToolTip(tr(f"nav_{key}"))
            self._navgroup.addButton(b)
            self.nav[key] = b
            sl.addWidget(b, 0, Qt.AlignHCenter)
        self.btn_history_nav = RailButton("clock", tr("rail_history"))
        self.btn_history_nav.setToolTip(tr("nav_history"))
        self.btn_history_nav.setCheckable(False)
        sl.addWidget(self.btn_history_nav, 0, Qt.AlignHCenter)
        sl.addStretch(1)
        self.btn_settings = QToolButton(toolTip=tr("settings"))
        self.btn_help = QToolButton(toolTip=tr("help"))
        self.btn_theme = QToolButton()
        for b in (self.btn_theme, self.btn_help, self.btn_settings):
            b.setCursor(Qt.PointingHandCursor)
            b.setIconSize(QSize(20, 20))
            sl.addWidget(b, 0, Qt.AlignHCenter)
        shell.addWidget(side)

        # ---------------------------------------------------------------- top bar
        self.btn_game = QPushButton(objectName="gameChip")
        self.btn_game.setCursor(Qt.PointingHandCursor)
        gl = QHBoxLayout(self.btn_game)
        gl.setContentsMargins(6, 4, 12, 4)
        gl.setSpacing(8)
        gl.addWidget(GameBadge(26))
        gcol = QVBoxLayout()
        gcol.setSpacing(0)
        gcol.addWidget(QLabel("GTA VI", objectName="rowTitle"))
        gcol.addWidget(QLabel(tr("game_chip_sub"), objectName="small"))
        gl.addLayout(gcol, 1)
        self.btn_game.setMinimumHeight(42)
        self.btn_game.setMinimumWidth(190)
        self.status_pill = QLabel(tr("stopped"), objectName="statusPill")
        pr = QHBoxLayout()  # profile
        pr.setSpacing(4)
        self.cmb_profile = QComboBox(toolTip=tr("profile_tip"))
        self.cmb_profile.setMinimumWidth(110)
        self.btn_profile = QToolButton(toolTip=tr("profile_manage"))
        self.btn_profile.setPopupMode(QToolButton.InstantPopup)
        menu = QMenu(self)
        menu.addAction(tr("profile_new"), self.new_profile)
        menu.addAction(tr("profile_dup"), lambda: self.new_profile(copy=True))
        menu.addAction(tr("profile_rename"), self.rename_profile)
        menu.addSeparator()
        menu.addAction(tr("profile_delete"), self.delete_profile)
        self.btn_profile.setMenu(menu)
        self.btn_profile.setStyleSheet("QToolButton::menu-indicator { image: none; }")
        pr.addWidget(self.cmb_profile, 1)
        pr.addWidget(self.btn_profile)
        self.btn_news = QToolButton(toolTip=tr("news"))
        self.btn_news.setToolButtonStyle(Qt.ToolButtonTextBesideIcon)
        self.btn_report = QToolButton(toolTip=tr("report"))
        self.btn_lang = QToolButton(toolTip="Magyar / English")
        self.btn_lang.setText("EN" if self.settings.language == "hu" else "HU")
        topbar = QFrame(objectName="topbar")
        tb = QHBoxLayout(topbar)
        tb.setContentsMargins(22, 10, 18, 10)
        tb.setSpacing(10)
        tb.addWidget(self.btn_game)
        tb.addSpacing(6)
        tb.addWidget(self.status_pill, 0, Qt.AlignVCenter)
        tb.addStretch(1)
        tb.addWidget(QLabel(tr("profile_label"), objectName="muted"))
        tb.addLayout(pr)
        tb.addSpacing(8)
        for b in (self.btn_news, self.btn_report, self.btn_lang):
            b.setCursor(Qt.PointingHandCursor)
            tb.addWidget(b)

        # ---------------------------------------------------------------- pages
        content = QWidget(objectName="content")
        outer = QVBoxLayout(content)
        outer.setContentsMargins(0, 0, 0, 0)
        outer.setSpacing(0)
        outer.addWidget(topbar)
        cl = QVBoxLayout()
        cl.setContentsMargins(28, 20, 28, 20)
        cl.setSpacing(14)
        outer.addLayout(cl, 1)
        # alert banner (all pages)
        self.alert = QFrame(objectName="alert")
        al = QHBoxLayout(self.alert)
        al.setContentsMargins(14, 10, 10, 10)
        self.alert_icon = QLabel()
        self.alert_text = QLabel(objectName="alertText", wordWrap=True)
        self.alert_help = QPushButton(tr("help"), objectName="link")
        al.addWidget(self.alert_icon)
        al.addWidget(self.alert_text, 1)
        al.addWidget(self.alert_help)
        self.alert.hide()
        self.pages = QStackedWidget()
        cl.addWidget(self.alert)
        cl.addWidget(self.pages, 1)
        shell.addWidget(content, 1)

        def page(title: str, sub: str = "", right: QWidget | None = None):
            w = QWidget()
            v = QVBoxLayout(w)
            v.setContentsMargins(0, 0, 0, 0)
            v.setSpacing(14)
            head = QHBoxLayout()
            tcol = QVBoxLayout()
            tcol.setSpacing(2)
            tcol.addWidget(QLabel(title, objectName="pageTitle"))
            if sub:
                s = QLabel(sub, objectName="pageSub", wordWrap=True)
                tcol.addWidget(s)
            head.addLayout(tcol, 1)
            if right is not None:
                head.addWidget(right, 0, Qt.AlignVCenter)
            v.addLayout(head)
            v.addSpacing(4)
            self.pages.addWidget(w)
            return v

        # --- home: control room (2.0) ------------------------------------------
        self.btn_start = QPushButton(tr("start"), objectName="primary")
        self.btn_start.setCursor(Qt.PointingHandCursor)
        self.btn_start.setMinimumHeight(46)
        from .apple import MetricCard
        hw = QWidget()
        hv = QHBoxLayout(hw)
        hv.setContentsMargins(0, 0, 0, 0)
        hv.setSpacing(18)
        lcol = QVBoxLayout()
        lcol.setSpacing(10)
        hv.addLayout(lcol, 1)
        thead = QVBoxLayout()
        thead.setSpacing(2)
        thead.addWidget(QLabel(tr("home_title"), objectName="pageTitle"))
        thead.addWidget(QLabel(tr("home_sub"), objectName="pageSub", wordWrap=True))
        lcol.addLayout(thead)
        lcol.addSpacing(4)
        pv = Group()
        pvl = QVBoxLayout()
        pvl.setContentsMargins(10, 10, 10, 10)
        pvl.setSpacing(8)
        self.preview = PreviewWidget()
        self.preview.setSizePolicy(QSizePolicy.Expanding, QSizePolicy.Expanding)
        self.preview.setMinimumHeight(300)
        pvl.addWidget(self.preview, 1)
        prow2 = QHBoxLayout()
        self.lbl_stats = QLabel(objectName="small")
        prow2.addWidget(self.lbl_stats, 1)
        self.btn_gameview = QPushButton(tr("game_view"))
        self.btn_gameview.setToolTip(tr("game_view_tip"))
        self.btn_gameview.hide()
        prow2.addWidget(self.btn_gameview)
        pvl.addLayout(prow2)
        self.lbl_ovstate = QLabel(objectName="small", wordWrap=True, textFormat=Qt.RichText)
        self.lbl_ovstate.hide()
        pvl.addWidget(self.lbl_ovstate)
        pv.lay.addLayout(pvl)
        lcol.addWidget(pv, 3)
        lcol.addWidget(section(tr("last")))
        last = Group()
        ll = QVBoxLayout()
        ll.setContentsMargins(16, 12, 16, 12)
        ll.setSpacing(6)
        self.lbl_log = QLabel("—", objectName="muted", wordWrap=True, textFormat=Qt.RichText)
        self.lbl_log.setAlignment(Qt.AlignLeft | Qt.AlignTop)
        self.lbl_log.setMinimumHeight(70)
        ll.addWidget(self.lbl_log, 1)
        lrow = QHBoxLayout()
        self.lbl_meta = QLabel(objectName="small")
        lrow.addWidget(self.lbl_meta, 1)
        self.btn_history = QPushButton(tr("history_open"), objectName="link")
        lrow.addWidget(self.btn_history)
        ll.addLayout(lrow)
        last.lay.addLayout(ll)
        lcol.addWidget(last, 1)
        self._log: dict[int, dict] = {}
        self.history: dict[int, dict] = {}            # every subtitle of this session (Subtitle history)

        # right: the control column
        rwrap = QScrollArea(widgetResizable=True)
        rwrap.setHorizontalScrollBarPolicy(Qt.ScrollBarAlwaysOff)
        rwrap.setFixedWidth(392)
        rw = QWidget()
        rwrap.setWidget(rw)
        rcol = QVBoxLayout(rw)
        rcol.setContentsMargins(0, 0, 8, 0)
        rcol.setSpacing(10)
        ctl = QFrame(objectName="card")
        ctll = QVBoxLayout(ctl)
        ctll.setContentsMargins(16, 14, 16, 16)
        ctll.setSpacing(10)
        ctll.addWidget(QLabel(tr("home_control"), objectName="cardTitle"))
        ctll.addWidget(self.btn_start)
        mgrid = QGridLayout()
        mgrid.setSpacing(8)
        self.m_sub, self.m_view = MetricCard(tr("m_sub")), MetricCard(tr("m_view"))
        self.m_read, self.m_lines = MetricCard(tr("m_read")), MetricCard(tr("m_lines"))
        for i, m in enumerate((self.m_sub, self.m_view, self.m_read, self.m_lines)):
            m.setObjectName("metricTile")
            mgrid.addWidget(m, i // 2, i % 2)
        ctll.addLayout(mgrid)
        rcol.addWidget(ctl)
        self._lat_hist: list[int] = []
        self._metrics_idle()
        self._metric_timer = QTimer(self, interval=1000, timeout=self._metric_view)
        self._metric_timer.start()
        rcol.addWidget(section(tr("home_quick")))
        quick = Group()
        self.tile_overlay = quick.add(GroupRow("layers", tr("tile_overlay")))
        self.tile_gphone = quick.add(GroupRow("message", tr("tile_gphone")))
        self.tile_zones = quick.add(GroupRow("grid", tr("tile_zones"), kind="nav"))
        self.tile_card = quick.add(GroupRow("video", tr("tile_card"), kind="nav"))
        rcol.addWidget(quick)
        rcol.addWidget(section(tr("home_phone")))
        mini = Group()
        self.row_phone = mini.add(GroupRow("phone", tr("home_phone_row"), kind="nav"))
        self.row_obs = mini.add(GroupRow("broadcast", tr("obs_title"), kind="nav"))
        rcol.addWidget(mini)
        rcol.addStretch(1)
        hv.addWidget(rwrap)
        self.pages.addWidget(hw)

        # --- source ---------------------------------------------------------
        sv = page(tr("nav_source"), tr("source_sub"))
        sv.addWidget(section(tr("source")))
        sg = Group()
        sgl = QVBoxLayout()
        sgl.setContentsMargins(16, 12, 16, 14)
        sgl.setSpacing(10)
        row = QHBoxLayout()
        self.cmb_source = QComboBox()
        self.cmb_source.setSizePolicy(QSizePolicy.Expanding, QSizePolicy.Fixed)
        self.btn_refresh = QToolButton(toolTip=tr("refresh"))
        row.addWidget(self.cmb_source, 1)
        row.addWidget(self.btn_refresh)
        sgl.addLayout(row)
        row2 = QHBoxLayout()
        self.btn_region = QPushButton(tr("select_region"))
        self.lbl_region = QLabel(objectName="small")
        row2.addWidget(self.btn_region)
        row2.addWidget(self.lbl_region, 1)
        sgl.addLayout(row2)
        orow = QHBoxLayout()
        self.chk_overlay = QCheckBox(tr("overlay_on"), toolTip=tr("overlay_tip"))
        self.lbl_overlay = QLabel(objectName="small", wordWrap=True)
        orow.addWidget(self.chk_overlay)
        orow.addWidget(self.lbl_overlay, 1)
        sgl.addLayout(orow)
        self.chk_overlay.hide()
        self.lbl_overlay.hide()
        sg.lay.addLayout(sgl)
        sv.addWidget(sg)
        sv.addWidget(section(tr("source_where")))
        note = Group()
        nl = QVBoxLayout()
        nl.setContentsMargins(16, 12, 16, 12)
        nl.addWidget(QLabel(tr("source_note"), objectName="muted", wordWrap=True, textFormat=Qt.RichText))
        note.lay.addLayout(nl)
        sv.addWidget(note)
        sv.addStretch(1)

        # --- phone & OBS ----------------------------------------------------
        phv = page(tr("nav_phone"), tr("phone_page_sub"))
        pcols = QHBoxLayout()
        pcols.setSpacing(18)
        phv.addLayout(pcols)
        pl1, pl2 = QVBoxLayout(), QVBoxLayout()
        pcols.addLayout(pl1, 1)
        pcols.addLayout(pl2, 1)
        pl1.addWidget(section(tr("phone")))
        ph = Group()
        phl = QVBoxLayout()
        phl.setContentsMargins(18, 16, 18, 16)
        phl.setSpacing(8)
        self.qr = QrWidget()
        self.qr.setFixedSize(190, 190)
        qrow = QHBoxLayout()
        qrow.addStretch(1)
        qrow.addWidget(self.qr)
        qrow.addStretch(1)
        phl.addLayout(qrow)
        phl.addWidget(QLabel(tr("phone_hint"), objectName="muted", wordWrap=True, alignment=Qt.AlignCenter))
        urow = QHBoxLayout()
        self.lbl_url = QLabel(objectName="muted", textInteractionFlags=Qt.TextSelectableByMouse)
        self.btn_copy = QToolButton(toolTip=tr("copy"))
        urow.addStretch(1)
        urow.addWidget(self.lbl_url)
        urow.addWidget(self.btn_copy)
        urow.addStretch(1)
        phl.addLayout(urow)
        pinrow = QHBoxLayout()
        pinrow.addStretch(1)
        pinrow.addWidget(QLabel(tr("pin"), objectName="muted"))
        pinrow.addSpacing(8)
        self.lbl_pin = QLabel(objectName="pin", textInteractionFlags=Qt.TextSelectableByMouse)
        pinrow.addWidget(self.lbl_pin)
        pinrow.addStretch(1)
        phl.addLayout(pinrow)
        self.lbl_streamer = QLabel(tr("streamer_hidden"), objectName="small", alignment=Qt.AlignCenter, wordWrap=True)
        self.btn_reveal = QPushButton(tr("streamer_reveal"), objectName="link")
        self.btn_reveal.clicked.connect(self._reveal_phone)
        rrow = QHBoxLayout()
        rrow.addStretch(1)
        rrow.addWidget(self.btn_reveal)
        rrow.addStretch(1)
        phl.addWidget(self.lbl_streamer)
        phl.addLayout(rrow)
        self._revealed = False
        self.lbl_clients = QLabel(tr("clients_none"), objectName="small", alignment=Qt.AlignCenter, wordWrap=True)
        phl.addWidget(self.lbl_clients)
        ph.lay.addLayout(phl)
        pl1.addWidget(ph)
        pl1.addStretch(1)
        pl2.addWidget(section(tr("obs_title")))
        obs = Group()
        self.row_streamer = obs.add(GroupRow("broadcast", tr("obs_streamer")))
        self.row_safe = obs.add(GroupRow("shield", tr("s_streamer")))
        ol = QVBoxLayout()
        ol.setContentsMargins(18, 16, 18, 16)
        ol.setSpacing(10)
        ol.addWidget(QLabel(tr("obs_hint"), objectName="muted", wordWrap=True))
        self.lbl_obs = QLabel(objectName="codeBox", textInteractionFlags=Qt.TextSelectableByMouse, wordWrap=True)
        ol.addWidget(self.lbl_obs)
        obr = QHBoxLayout()
        self.btn_obs_copy = QPushButton(tr("obs_copy"))
        obr.addWidget(self.btn_obs_copy)
        obr.addStretch(1)
        ol.addLayout(obr)
        self.chk_obs_place = QCheckBox(tr("obs_place"))
        self.chk_obs_place.setToolTip(tr("obs_place_tip"))
        self.chk_obs_orig = QCheckBox(tr("obs_orig"))
        self.chk_obs_nobg = QCheckBox(tr("obs_nobg"))
        for w in (self.chk_obs_place, self.chk_obs_orig, self.chk_obs_nobg):
            ol.addWidget(w)
        ol.addWidget(QLabel(tr("obs_params"), objectName="small", wordWrap=True, textFormat=Qt.RichText))
        obs.lay.addLayout(ol)
        pl2.addWidget(obs)
        pl2.addStretch(1)

        # --- translation ----------------------------------------------------
        tv = page(tr("nav_translate"), tr("translate_sub"))
        tv.addWidget(section(tr("core_title")))
        from .view_page import Seg
        cg = Group()
        cl2 = QVBoxLayout()
        cl2.setContentsMargins(16, 14, 16, 14)
        cl2.setSpacing(8)
        self.seg_core = Seg([tr("core_vit"), tr("core_sb")], self._on_core)
        crow2 = QHBoxLayout()
        crow2.addWidget(self.seg_core)
        crow2.addStretch(1)
        cl2.addLayout(crow2)
        self.lbl_core = QLabel(objectName="small", wordWrap=True)
        cl2.addWidget(self.lbl_core)
        cg.lay.addLayout(cl2)
        tv.addWidget(cg)
        self._update_core()
        tv.addWidget(section(tr("translator")))
        trc = Group()
        tl = QVBoxLayout()
        tl.setContentsMargins(16, 14, 16, 14)
        tl.setSpacing(9)
        self.cmb_engine = QComboBox()
        for k in ("argos", "deepl", "google", "libre"):
            self.cmb_engine.addItem(tr(f"engine_{k}"), k)
        tl.addWidget(self.cmb_engine)
        self.ed_key = QLineEdit(echoMode=QLineEdit.Password)
        tl.addWidget(self.ed_key)
        self.lbl_langs = QLabel(objectName="small")
        tl.addWidget(self.lbl_langs)
        self.lbl_model = QLabel(objectName="small", wordWrap=True)
        tl.addWidget(self.lbl_model)
        self.btn_model = QPushButton(tr("download_model"))
        mrow = QHBoxLayout()
        mrow.addWidget(self.btn_model)
        mrow.addStretch(1)
        tl.addLayout(mrow)
        self.prog = QProgressBar(textVisible=False, maximumHeight=6)
        self.prog.hide()
        tl.addWidget(self.prog)
        trc.lay.addLayout(tl)
        tv.addWidget(trc)
        tv.addWidget(section(tr("tm_title")))
        tmg = Group()
        tml = QVBoxLayout()
        tml.setContentsMargins(16, 12, 16, 12)
        self.lbl_tm = QLabel(objectName="muted", wordWrap=True)
        tml.addWidget(self.lbl_tm)
        self.chk_learn = QCheckBox(tr("learn_mode"))
        self.chk_learn.setChecked(self.profile.learn_mode)
        tml.addWidget(self.chk_learn)
        self.lbl_privacy = QLabel(objectName="small", wordWrap=True)
        tml.addWidget(self.lbl_privacy)
        tmg.lay.addLayout(tml)
        tv.addWidget(tmg)
        tv.addStretch(1)

        # --- game picker ----------------------------------------------------
        gv = page(tr("game_pick_title"), tr("game_pick_sub"))
        grow = QHBoxLayout()
        grow.setSpacing(18)
        self.tile_gta = GameTile("GTA VI", tr("game_gta_sub"))
        self.tile_gta.setChecked(True)
        self.tile_more = GameTile(tr("game_more"), tr("game_more_sub"), available=False)
        grow.addWidget(self.tile_gta)
        grow.addWidget(self.tile_more)
        grow.addStretch(1)
        gv.addLayout(grow)
        crow = QHBoxLayout()
        self.btn_game_go = QPushButton(tr("game_go"), objectName="primary")
        self.btn_game_go.setCursor(Qt.PointingHandCursor)
        self.btn_game_go.setMinimumSize(150, 44)
        crow.addWidget(self.btn_game_go)
        crow.addStretch(1)
        gv.addLayout(crow)
        gv.addStretch(1)
        from .view_page import ViewPage
        self.view_page = ViewPage(self)
        self.pages.addWidget(self.view_page)
        self._page_index = {"home": 0, "source": 1, "phone": 2, "translate": 3, "game": 4, "view": 5}
        self.nav["home"].setChecked(True)

    def show_page(self, key: str):
        self.pages.setCurrentIndex(self._page_index[key])
        self._navgroup.setExclusive(False)
        for k, b in self.nav.items():
            b.setChecked(k == key)
        self._navgroup.setExclusive(True)
        self._recolor_nav()

    def _recolor_nav(self):
        c = self.colors()
        for b in self.nav.values():
            b.recolor(c)
        self.btn_history_nav.recolor(c)

    def obs_url(self) -> str:
        proto = "https" if self.settings.https else "http"
        q = []
        if not getattr(self.profile, "obs_game", True):
            q.append("layout=line")
        if self.settings.obs_orig:
            q.append("orig=1")
        if self.settings.obs_nobg:
            q.append("bg=0")
        return f"{proto}://127.0.0.1:{self.settings.port}/overlay" + ("?" + "&".join(q) if q else "")

    def _obs_options(self, *_):
        restart = self.profile.obs_game != self.chk_obs_place.isChecked() and self.engine.running
        self.profile.obs_game = self.chk_obs_place.isChecked()
        self.settings.obs_orig = self.chk_obs_orig.isChecked()
        self.settings.obs_nobg = self.chk_obs_nobg.isChecked()
        self._save_profile()
        self.lbl_obs.setText(self.obs_url())
        if restart:                      # the loop reads the flag at start
            self.engine.start(self.engine.window_id)

    def _copy_obs(self):
        QGuiApplication.clipboard().setText(self.obs_url())
        self.btn_obs_copy.setText(tr("copied"))
        QTimer.singleShot(1800, lambda: self.btn_obs_copy.setText(tr("obs_copy")))

    def _choose_game(self):
        self.settings.game = "gta6"
        self.settings.save()
        self.show_page("home")

    def _connect(self):
        b = self.bridge
        b.status.connect(self._on_status)
        b.preview.connect(lambda img, boxes: self.preview.set_frame(img, boxes))
        b.subtitle.connect(self._on_subtitle)
        b.stats.connect(self._on_stats)
        b.clients.connect(self._on_clients)
        b.download.connect(self._on_download)
        b.download_done.connect(self._on_download_done)
        b.overlay.connect(self._route_overlay)
        b.vit.connect(self._on_vit)
        self.btn_gameview.clicked.connect(self.open_gameview)
        b.ocr_ready.connect(self._on_ocr_ready)
        b.phone.connect(self._on_phone)
        self.chk_overlay.toggled.connect(self._on_overlay_toggled)
        self.tile_overlay.clicked.connect(lambda: self.chk_overlay.setChecked(not self.chk_overlay.isChecked()))
        self.tile_gphone.clicked.connect(self._toggle_gphone)
        self.tile_zones.clicked.connect(lambda: self.open_settings("zones"))
        self.tile_card.clicked.connect(self._card_tile)
        self.btn_start.clicked.connect(self.toggle_run)
        self.btn_refresh.clicked.connect(lambda: self.refresh_sources())
        self.cmb_source.activated.connect(self._on_source_changed)
        self.btn_region.clicked.connect(self.select_region)
        self.btn_copy.clicked.connect(self._copy_url)
        self.btn_theme.clicked.connect(self.toggle_theme)
        self.btn_lang.clicked.connect(self.toggle_language)
        self.btn_help.clicked.connect(lambda: HelpDialog(self).exec())
        self.btn_report.clicked.connect(self.open_report)
        self.btn_history.clicked.connect(self.open_history)
        self.chk_learn.toggled.connect(self._on_learn)
        self.btn_settings.clicked.connect(lambda: self.open_settings())
        self.btn_news.clicked.connect(self.open_news)
        b.feed.connect(self._on_feed)
        self.cmb_profile.activated.connect(lambda i: self.switch_profile(self.cmb_profile.itemText(i)))
        self.lbl_langs.linkActivated.connect(lambda _: self.open_settings("translate"))
        self.alert_help.clicked.connect(lambda: self.install_update() if self._alert_topic == "update_install"
                                        else self.open_report() if self._alert_topic == "report"
                                        else self.open_news() if self._alert_topic == "update"
                                        else HelpDialog(self, self._alert_topic).exec())
        self.cmb_engine.currentIndexChanged.connect(self._on_engine_changed)
        self.ed_key.editingFinished.connect(self._on_key_changed)
        self.btn_model.clicked.connect(self.download_model)
        self._alert_topic = ""
        for key, b in self.nav.items():
            b.clicked.connect(lambda _=False, k=key: self.show_page(k))
        self.btn_history_nav.clicked.connect(self.open_history)
        self.btn_game.clicked.connect(lambda: self.show_page("game"))
        self.btn_game_go.clicked.connect(self._choose_game)
        self.tile_gta.clicked.connect(lambda: self.tile_gta.setChecked(True))
        self.btn_obs_copy.clicked.connect(self._copy_obs)
        for w in (self.chk_obs_place, self.chk_obs_orig, self.chk_obs_nobg):
            w.toggled.connect(self._obs_options)
        self.row_phone.clicked.connect(lambda: self.show_page("phone"))
        self.row_obs.clicked.connect(lambda: self.show_page("phone"))
        # streamer mode = the on-screen translation off: English stays on your screen, viewers get the OBS page
        self.row_streamer.clicked.connect(lambda: self.chk_overlay.setChecked(not self.chk_overlay.isChecked()))
        self.row_safe.clicked.connect(self._toggle_safe)
        if not getattr(self.settings, "game", ""):
            self.show_page("game")

    # ------------------------------------------------------------------ theme / language
    def colors(self):
        return theme.DARK if self.settings.theme == "dark" else theme.LIGHT

    def apply_theme(self):
        c = self.colors()
        app = QApplication.instance()
        app.setPalette(theme.palette(c))
        app.setStyleSheet(theme.stylesheet(c))
        m = c["muted"]
        self.btn_theme.setIcon(icon("moon" if self.settings.theme == "light" else "sun", m))
        self.btn_help.setIcon(icon("help", m))
        self.btn_report.setIcon(icon("flag", m))
        self.btn_settings.setIcon(icon("settings", m))
        self.btn_news.setIcon(icon("bell", c["accent"] if getattr(self, "remote", None) and self.remote.unread else m))
        self.btn_profile.setIcon(icon("more", m))
        self.btn_refresh.setIcon(icon("refresh", m))
        self.btn_copy.setIcon(icon("copy", m, 16))
        self.btn_region.setIcon(icon("crop", c["text"], 16))
        self.alert_icon.setPixmap(icon("alert", c["warn"]).pixmap(20, 20))
        for t in (self.tile_gta, self.tile_more):
            t.colors = c
            t.update()
        self._recolor_nav()
        if hasattr(self, "view_page"):
            self.view_page.recolor(c)
        if hasattr(self, "tile_overlay"):
            self._update_tiles()
        self._update_start_button()

    def toggle_theme(self):
        self.settings.theme = "dark" if self.settings.theme == "light" else "light"
        self.settings.save()
        self.apply_theme()

    def toggle_language(self):
        self.settings.language = "en" if self.settings.language == "hu" else "hu"
        self.settings.save()
        QMessageBox.information(self, APP_NAME, "Restart the app to switch language. / Indítsd újra a nyelvváltáshoz."
                                if self.settings.language == "en" else
                                "Indítsd újra az alkalmazást a nyelvváltáshoz. / Restart to switch language.")

    # ------------------------------------------------------------------ sources
    def refresh_sources(self, select_saved=False):
        try:
            self.sources = list_sources(self.capture)
        except CaptureError as e:
            self._show_alert(str(e))
            self.sources = []
        self.cmb_source.clear()
        c = self.colors()["muted"]
        for s in self.sources:
            self.cmb_source.addItem(icon("window" if s["kind"] == "window" else "monitor", c, 16), s["label"])
        idx = None
        p = self.profile
        if p.source_kind == "window" and p.window_title and not any(
                s["kind"] == "window" and (s["title"] == p.window_title or p.window_title.lower() in s["title"].lower()
                                          or s["title"].lower() in p.window_title.lower()) for s in self.sources):
            # the saved window (e.g. the Remote Play app) is not open yet: keep waiting for it instead of
            # silently switching to another source
            self.sources.insert(0, {"kind": "window", "ident": None, "title": p.window_title, "stream": True,
                                    "waiting": True, "label": tr("source_waiting", name=p.window_title)})
            self.cmb_source.insertItem(0, icon("window", c, 16), self.sources[0]["label"])
        if p.source_kind == "device" and p.device_name and not any(
                s["kind"] == "device" and (s["ident"] == p.device_id or s["title"] == p.device_name)
                for s in self.sources):
            # the capture card is not plugged in yet: wait for it (picked up as soon as it appears)
            # instead of silently switching to the desktop
            self.sources.insert(0, {"kind": "device", "ident": None, "title": p.device_name, "stream": True,
                                    "waiting": True, "label": tr("source_waiting_card", name=p.device_name)})
            self.cmb_source.insertItem(0, icon("monitor", c, 16), self.sources[0]["label"])
        if p.source_kind:
            for i, s in enumerate(self.sources):
                if p.source_kind == "window" and s["kind"] == "window" and s["title"] == p.window_title:
                    idx = i
                    break
                if p.source_kind == "device" and s["kind"] == "device" and (
                        s["ident"] == p.device_id or s["title"] == p.device_name or s.get("waiting")):
                    idx = i
                    break
                if p.source_kind == "screen" and s["kind"] == "screen" and s["ident"] == p.screen_index:
                    idx = i if idx is None else idx
            if p.source_kind == "window" and idx is None and p.window_title:
                low = p.window_title.lower()
                for i, s in enumerate(self.sources):
                    if s["kind"] == "window" and (low in s["title"].lower() or s["title"].lower() in low):
                        idx = i
                        break
        if idx is None:
            idx = best_source(self.sources)
        self._source_keys = self._keys()
        if self.sources:
            self.cmb_source.setCurrentIndex(idx)
            self._apply_source(self.sources[idx], save=False)
        self._update_region_label()

    def _keys(self):
        return [(s["kind"], s["ident"], s["title"]) for s in self.sources if not s.get("waiting")]

    def _auto_refresh(self):
        """Windows come and go (the Remote Play app starts together with us): keep the list current and
        switch to the saved window as soon as it appears."""
        if self.cmb_source.view().isVisible():
            return                                     # the user is choosing right now
        try:
            fresh = list_sources(self.capture)
        except CaptureError:
            return
        self._card_watch()
        if [(s["kind"], s["ident"], s["title"]) for s in fresh] == getattr(self, "_source_keys", None):
            return
        # a capture card that was unplugged: drop its dead session, so plugging it back in (often under
        # the same /dev/videoN) opens it fresh
        present = {str(s["ident"]) for s in fresh if s["kind"] == "device"}
        for k in [k for k in self.devices.sessions if k not in present]:
            if self.gameview:
                self.gameview.close()
            self.devices.sessions.pop(k).close()
        cur = self.current_source()
        waiting = bool(cur and cur.get("waiting"))
        self.refresh_sources(select_saved=True)
        now = self.current_source()
        if waiting and now and not now.get("waiting") and now["kind"] == "window":
            self.engine.window_id = now["ident"]
            if self._autostart_pending and not self.engine.running:
                self.toggle_run()
        elif waiting and now and not now.get("waiting") and now["kind"] == "device":
            if self._autostart_pending and not self.engine.running:
                self.toggle_run()
        self._update_tiles()

    def _card_watch(self):
        """Capture card stream died (console rest mode, HDMI mode switch, USB reset): restart it in place."""
        gv = self.gameview
        if gv is not None and getattr(gv, "state_changed", False):  # switched in the Game View window: remember it
            gv.state_changed = False
            st, p = gv.state, self.profile
            p.neural = bool(st.get("n", p.neural))
            p.view_sharp, p.view_latency = st.get("s", p.view_sharp), st.get("l", p.view_latency)
            p.view_aspect, p.view_hud = st.get("a", p.view_aspect), bool(st.get("h", p.view_hud))
            self._save_profile()
        if gv is not None and getattr(gv, "closed", False):       # the DLSS 5 view's window was closed
            crashed = getattr(gv, "crashed", False)
            gv.close()
            sess = self.devices.sessions.get(self.profile.device_id)
            if sess is not None:
                sess.set_audio(self.profile.device_audio_id, False)
            self.gameview = None
            now = time.time()
            if crashed and now - getattr(self, "_nr_restart_t", 0) > 20:   # once per 20 s, never in a loop
                self._nr_restart_t = now
                logging.getLogger(__name__).info("restarting the DLSS 5 Game View")
                self.open_gameview()
        if self.profile.source_kind != "device":
            return
        sess = self.devices.sessions.get(self.profile.device_id)
        if sess is None or not sess.stalled():
            return
        if sess._restarts >= 3 and not getattr(sess, "_reopened", False):
            # in-place stop/start did not bring the picture back: close the card and open it fresh
            logging.getLogger(__name__).info("capture card: still no frames, reopening the device")
            self.reopen_device()
            new = self.devices.sessions.get(self.profile.device_id)
            if new is not None:
                new._reopened = True
            return
        if sess.restart():
            logging.getLogger(__name__).info("capture card: no frames, stream restarted (try %d)", sess._restarts)

    def _update_overlay_ui(self):
        p = self.profile
        win = p.source_kind in ("window", "device")
        self.chk_overlay.blockSignals(True)
        self.chk_overlay.setChecked(p.overlay)
        self.chk_overlay.setEnabled(win)
        self.chk_overlay.blockSignals(False)
        self.lbl_overlay.setText(tr("overlay_hint_device") if p.source_kind == "device"
                                 else tr("overlay_hint") if win else tr("overlay_need_window"))
        self.overlay.scale = p.overlay_scale
        self._update_tiles()

    def _update_tiles(self):
        p, c = self.profile, self.colors()
        win = p.source_kind in ("window", "device")
        if not win:
            self.tile_overlay.set_state("disabled", tr("tile_overlay_need"), c)
        else:
            self.tile_overlay.set_state("on" if p.overlay else "off",
                                        tr("tile_on_game") if p.overlay else tr("tile_off"), c)
        self.tile_gphone.set_state("on" if p.game_phone else "off",
                                   tr("tile_gphone_on") if p.game_phone else tr("tile_off"), c)
        n = sum(1 for z in p.zones if z.get("on", True))
        self.tile_zones.set_state("on" if n else "action", tr("tile_zones_n", n=n) if n else tr("tile_zones_add"), c)
        if p.source_kind == "device":
            self.tile_card.set_state("on", tr("tile_card_view"), c)
        else:
            self.tile_card.set_state("action", tr("tile_card_how"), c)
        self.row_phone.set_state("action", tr("home_phone_sub"), c)
        self.row_obs.set_state("action", tr("obs_row_sub"), c)
        self.row_safe.set_state("on" if self.settings.streamer_mode else "off", tr("safe_sub"), c)
        self.row_streamer.set_state("on" if not p.overlay else "off",
                                    tr("obs_streamer_on") if not p.overlay else tr("obs_streamer_off"), c)

    def _toggle_gphone(self):
        self.profile.game_phone = not self.profile.game_phone
        self._save_profile()
        self._update_tiles()
        if not self.profile.game_phone:
            self._on_phone(None)
        if self.engine.running:
            self.engine.start(self.engine.window_id)

    def _card_tile(self):
        if self.profile.source_kind == "device":
            self.show_page("view")                   # every Game View switch lives on its own page
        else:
            HelpDialog(self, "capture_card").exec()

    def _on_overlay_toggled(self, on):
        self.profile.overlay = on
        self._save_profile()
        self._update_tiles()
        if not on:
            self.overlay.clear()
        if self.engine.running:          # the loop reads the flag at start
            self.engine.start(self.engine.window_id)

    def _on_source_changed(self, i):
        if 0 <= i < len(self.sources):
            self._apply_source(self.sources[i])

    def _open_device(self, dev_id: str | None):
        """Keep exactly the selected capture device open (it is shared with the Game View)."""
        from ..capture.device import DeviceSession
        for k in list(self.devices.sessions):
            if k != dev_id:
                if self.gameview:
                    self.gameview.close()
                self.devices.sessions.pop(k).close()
        if dev_id and dev_id not in self.devices.sessions:
            p = self.profile
            try:
                sess = self.devices.sessions[dev_id] = DeviceSession(dev_id, p.device_audio_id, False, p.device_format,
                                                                               p.low_latency, p.device_audio_out)
                if sess.usb2:
                    self._show_alert(tr("err_card_usb2"), "capture_card")
            except CaptureError as e:
                self._show_alert(str(e), "capture_card")

    def reopen_device(self):
        """Format or audio input changed in the settings."""
        if self.profile.source_kind != "device":
            return
        was = self.engine.running
        if was:
            self.engine.stop()
        if self.gameview:
            self.gameview.close()
        self._open_device(None)
        self._open_device(self.profile.device_id)
        if was:
            self.toggle_run()

    def open_gameview(self):
        from .gameview import GameView
        sess = self.devices.sessions.get(self.profile.device_id)
        if not sess:
            return
        from .. import neural
        if isinstance(self.gameview, neural.NrView):
            return                                    # its window is the worker's own (F11 there)
        if self.gameview is None and self.profile.ask_launch and not getattr(self, "_launch_skip", False):
            from .launch_dialog import LaunchDialog
            dlg = LaunchDialog(self, sess)
            if dlg.exec() != LaunchDialog.Accepted:
                return
            dlg.apply()
            self._save_profile()
        # the Vulkan worker view (exact BT.709 conversion, vsync, frame generation on its own swapchain) whenever it is
        # installed – the picture looks like a proper video player's; DLSS 5 is a switch inside it
        if self.gameview is None and neural.view_available():
            try:
                fi_mult = self.profile.fg_multiplier if self.profile.framegen in ("auto", "lsfg") else 0
                p = self.profile
                self.gameview = neural.NrView(sess, self.overlay, self.phone_panel, neural=bool(p.neural),
                                              lsfg_mult=fi_mult, stable=p.nr_stable, sharp=p.view_sharp,
                                              latency=p.view_latency, aspect=p.view_aspect, hud=p.view_hud)
                self.gameview.set_look(self.profile.nr_style, self.profile.nr_intensity, self.profile.nr_skin)
                telemetry.stats.mode("game_view_dlss5" if p.neural else "game_view")
                sess.audio_out_id = self.profile.device_audio_out
                sess.set_audio(self.profile.device_audio_id, self.profile.device_audio)
                logging.getLogger(__name__).info("Game View: Vulkan worker view (DLSS 5 %s, lsfg %s×)",
                                                 "on" if self.profile.neural else "off", fi_mult)
                return
            except Exception:  # noqa: BLE001
                logging.getLogger(__name__).exception("DLSS 5 view failed, using the normal Game View")
                self.gameview = None
        if self.gameview is None:
            def closed():
                sess.set_audio(self.profile.device_audio_id, False)
                sess.set_neural(False)
                self.gameview = None
            self.gameview = None
            try:
                from .gameview_gpu import GpuGameView, gpu_available
                if gpu_available():
                    self.gameview = GpuGameView(sess, on_close=closed, mode=self.profile.framegen,
                                                low_latency=self.profile.low_latency,
                                                multiplier=self.profile.fg_multiplier)
            except Exception:  # noqa: BLE001  – no Qt Quick / GPU: the classic view still works
                import logging
                logging.getLogger(__name__).exception("GPU Game View failed, using the classic one")
                self.gameview = None
            if self.gameview is None:
                sess.framegen_wanted = False
                self.gameview = GameView(sess, on_close=closed)
            self.gameview.scale = self.profile.overlay_scale
            if getattr(self.gameview, "root", None) is not None:
                self.gameview.root.setProperty("upscale", bool(self.profile.upscale))
            sess.audio_out_id = self.profile.device_audio_out
            sess.set_audio(self.profile.device_audio_id, self.profile.device_audio)
            if sess.set_neural(self.profile.neural):
                logging.getLogger(__name__).info("Game View: experimental DLSS 5 neural rendering on")
        self.gameview.show()
        self.gameview.raise_()
        self.gameview.activateWindow()

    def _on_engine_phone(self, state):
        if state:
            self.server.publish({k: v for k, v in state.items() if k in ("type", "header", "items")})
        else:
            self.server.publish({"type": "phone", "items": []})
        self.bridge.phone.emit(state)

    def _on_phone(self, state):
        from PySide6.QtCore import QRect
        if self.profile.source_kind == "device":
            self.phone_panel.show_state(None, QRect(), QRect())
            if self.gameview:
                self.gameview.show_phone(state if self.profile.overlay else None)
            return
        if not state or not self.profile.overlay or self.profile.source_kind != "window":
            self.phone_panel.show_state(None, QRect(), QRect())
            return
        scr = QGuiApplication.primaryScreen()
        dpr = scr.devicePixelRatio() if scr else 1.0
        fx, fy, fw, fh = state["frame"]
        x0, y0, x1, y1 = state["rect"]
        self.phone_panel.show_state(state, QRect(int(fx / dpr), int(fy / dpr), int(fw / dpr), int(fh / dpr)),
                                    QRect(int(x0 / dpr), int(y0 / dpr), int((x1 - x0) / dpr), int((y1 - y0) / dpr)))

    def _route_overlay(self, boxes):
        if self.profile.source_kind == "device":
            if self.gameview:
                self.gameview.update_boxes(boxes if self.profile.overlay else [])
        else:
            self.overlay.update(boxes)

    def _apply_source(self, s, save=True):
        p = self.profile
        if s.get("waiting"):
            self.engine.window_id = None              # the engine finds the window by its title once it opens
            self.btn_gameview.setVisible(False)
            self._update_region_label()
            return
        p.source_kind = s["kind"]
        self._open_device(s["ident"] if s["kind"] == "device" else None)
        self.btn_gameview.setVisible(s["kind"] == "device")
        if s["kind"] == "device":
            p.device_id, p.device_name = s["ident"], s["title"]
        elif s["kind"] == "window":
            p.window_title = s["title"]
            self.engine.window_id = s["ident"]
        else:
            p.screen_index = int(s["ident"])
        if save:
            self._save_profile()
        self._update_region_label()
        self._update_overlay_ui()

    def current_source(self):
        i = self.cmb_source.currentIndex()
        return self.sources[i] if 0 <= i < len(self.sources) else None

    def grab_source(self, full=True):
        s = self.current_source()
        if not s:
            return None
        if s.get("waiting"):
            raise CaptureError(tr("err_window_gone"), "window_gone")
        return self.capture.grab(s["kind"], s["ident"])

    def select_region(self):
        try:
            img = self.grab_source()
        except CaptureError as e:
            self._show_alert(self._err_text(e.code, str(e)), e.code)
            return
        if img is None:
            return
        self.hide() if self.current_source()["kind"] == "screen" else None
        dlg = RegionSelector(img, self.profile.region)
        ok = dlg.exec()
        self.show()
        if ok and dlg.result_region:
            self.profile.region = [round(v, 4) for v in dlg.result_region]
            self._save_profile()
            self._update_region_label()
            self._idle_preview(force=True)
        return ok

    def _update_region_label(self):
        s = self.current_source()
        try:
            if s and not s.get("waiting"):
                sw, sh = self.capture.source_size(s["kind"], s["ident"])
                fx, fy, fw, fh = self.profile.region
                self.lbl_region.setText(tr("region_set", w=int(fw * sw), h=int(fh * sh)))
                return
        except CaptureError:
            pass
        self.lbl_region.setText(tr("region_missing"))

    def _idle_preview(self, force=False):
        """When not running, still show what the region currently contains."""
        if self.engine.running and not force:
            return
        s = self.current_source()
        if not s or not self.isVisible():
            return
        if s.get("waiting"):
            self.preview.clear_frame(tr("source_waiting", name=s["title"]))
            return
        try:
            sw, sh = self.capture.source_size(s["kind"], s["ident"])
            fx, fy, fw, fh = self.profile.region
            img = self.capture.grab(s["kind"], s["ident"], (int(fx * sw), int(fy * sh), int(fw * sw), int(fh * sh)))
            self.preview.set_frame(img, [])
            if self.alert.isVisible() and self._alert_topic in ERR_KEYS:
                self.alert.hide()
        except CaptureError as e:
            self.preview.clear_frame(self._err_text(e.code, str(e)))

    # ------------------------------------------------------------------ profile / translator
    def _save_profile(self):
        self.settings.save_profile(self.profile)
        self.settings.active_profile = self.profile.name
        self.settings.save()
        self.engine.profile = self.profile

    def _update_translator(self):
        if hasattr(self, "seg_core"):
            self._update_core()
        p = self.profile
        self.cmb_engine.blockSignals(True)
        self.cmb_engine.setCurrentIndex(max(0, self.cmb_engine.findData(p.engine)))
        self.cmb_engine.blockSignals(False)
        key = {"deepl": ("deepl_key", tr("deepl_key")), "google": ("google_key", tr("google_key")),
               "libre": ("libre_url", tr("libre_url"))}.get(p.engine)
        self.ed_key.setVisible(bool(key))
        if key:
            self.ed_key.setPlaceholderText(key[1])
            self.ed_key.setEchoMode(QLineEdit.Normal if p.engine == "libre" else QLineEdit.Password)
            self.ed_key.setText(getattr(self.settings, key[0]))
        names = {c: (hu if self.settings.language == "hu" else en) for c, hu, en in LANGS}
        self.lbl_langs.setText(f'{names.get(p.source_lang, p.source_lang)} → {names.get(p.target_lang, p.target_lang)}'
                               f' · <a href="#" style="color:{self.colors()["accent"]}">{tr("change")}</a>')
        models = installed_models()
        have = (p.source_lang, p.target_lang) in models or (
            (p.source_lang, "en") in models and ("en", p.target_lang) in models)
        if hasattr(self, "chk_learn"):
            self.chk_learn.blockSignals(True)
            self.chk_learn.setChecked(p.learn_mode)
            self.chk_learn.blockSignals(False)
        pair = (p.source_lang, p.target_lang)
        precise = precise_installed(*pair)
        can_precise = have and not precise and pair in PRECISE and p.engine == "argos"
        self.lbl_model.setText(tr("model_precise") if precise else
                               tr("model_std", mb=PRECISE[pair]["size_mb"]) if can_precise else
                               tr("model_ok") if have else tr("model_missing"))
        self.lbl_model.setVisible(p.engine == "argos" or not have)
        from ..translate.memory import memory
        n_tm = memory().count(p.target_lang) if p.source_lang == "en" else 0
        self.lbl_tm.setText(tr("tm_info", n=f"{n_tm:,}".replace(",", "\u202f")))
        self.lbl_tm.setVisible(n_tm > 0)
        self.btn_model.setVisible(not have or can_precise)
        self.btn_model.setText(tr("precise_get") if can_precise else tr("download_model"))
        self.btn_model.setIcon(icon("download", self.colors()["text"], 16))
        self.lbl_privacy.setText(tr("privacy_online", engine=self.cmb_engine.currentText().split(" (")[0])
                                 if p.engine in ONLINE else tr("privacy_offline"))

    def _on_engine_changed(self, _i):
        self.profile.engine = self.cmb_engine.currentData()
        self._save_profile()
        self._update_translator()

    def _on_key_changed(self):
        attr = {"deepl": "deepl_key", "google": "google_key", "libre": "libre_url"}.get(self.profile.engine)
        if attr:
            setattr(self.settings, attr, self.ed_key.text().strip())
            self.settings.save()

    def download_model(self):
        p = self.profile
        self.btn_model.setEnabled(False)
        self.prog.show()
        self.prog.setValue(0)

        def run():
            try:
                models = installed_models()
                pair = (p.source_lang, p.target_lang)
                if pair in models and pair in PRECISE and not precise_installed(*pair):
                    download_precise(*pair, progress=lambda d, t: self.bridge.download.emit(d, t))
                    self.engine._argos._models.pop(pair, None)      # use the new model from the next line on
                    self.bridge.download_done.emit("")
                    return
                pairs = [(p.source_lang, p.target_lang)]
                if p.source_lang != "en" and p.target_lang != "en":
                    pairs = [(s, t) for s, t in ((p.source_lang, "en"), ("en", p.target_lang)) if (s, t) not in models]
                for s_, t_ in pairs:
                    download_model(s_, t_, lambda d, t: self.bridge.download.emit(d, t))
                self.bridge.download_done.emit("")
            except Exception as e:  # noqa: BLE001
                self.bridge.download_done.emit(str(e))
        threading.Thread(target=run, daemon=True).start()

    def _on_download(self, done, total):
        if total:
            self.prog.setMaximum(100)
            self.prog.setValue(int(done * 100 / total))
            self.lbl_model.setText(tr("downloading", p=int(done * 100 / total)))

    def _on_download_done(self, err):
        self.prog.hide()
        self.btn_model.setEnabled(True)
        if err:
            self.lbl_model.setText(err)
        else:
            self._update_translator()

    # ------------------------------------------------------------------ profiles / settings
    def _fill_profiles(self):
        self.cmb_profile.blockSignals(True)
        self.cmb_profile.clear()
        self.cmb_profile.addItems(self.settings.profile_names())
        self.cmb_profile.setCurrentText(self.profile.name)
        self.cmb_profile.blockSignals(False)

    def switch_profile(self, name: str, save_current: bool = True):
        if name == self.profile.name:
            return
        if save_current:
            self._save_profile()
        was = self.engine.running
        if was:
            self.engine.stop()
        self.settings.active_profile = name
        self.profile = self.settings.profile(name)
        self.settings.save()
        self.engine.profile = self.profile
        self._fill_profiles()
        self.overlay.clear()
        self.refresh_sources(select_saved=True)
        self._update_translator()
        self._idle_preview(force=True)
        if was:
            self.toggle_run()

    def _ask_name(self, title, value=""):
        name, ok = QInputDialog.getText(self, title, tr("profile_name"), text=value)
        name = name.strip()
        if not ok or not name:
            return None
        if name in self.settings.profile_names() and name != value:
            QMessageBox.warning(self, title, tr("profile_exists"))
            return None
        return name

    def new_profile(self, copy=False):
        name = self._ask_name(tr("profile_dup") if copy else tr("profile_new"))
        if not name:
            return
        self._save_profile()
        if copy:
            p = Profile.from_dict(dict(self.profile.__dict__))
            p.name = name
        else:      # a new game: keep the chosen source, everything else default
            p = Profile(name=name, source_kind=self.profile.source_kind, window_title=self.profile.window_title,
                        screen_index=self.profile.screen_index, engine=self.profile.engine)
        self.settings.save_profile(p)
        self.settings.save()
        self.switch_profile(name)

    def rename_profile(self):
        old = self.profile.name
        name = self._ask_name(tr("profile_rename"), old)
        if not name or name == old:
            return
        self.settings.profiles = [q for q in self.settings.profiles if q.get("name") != old]
        self.profile.name = name
        self._save_profile()
        self._fill_profiles()

    def delete_profile(self):
        if len(self.settings.profiles) < 2:
            QMessageBox.information(self, APP_NAME, tr("profile_last"))
            return
        if QMessageBox.question(self, APP_NAME, tr("profile_delete_q", name=self.profile.name)) != QMessageBox.Yes:
            return
        old = self.profile.name
        self.settings.delete_profile(old)
        self.switch_profile(self.settings.profile_names()[0], save_current=False)

    def _on_feed(self):
        n = self.remote.unread
        self.btn_news.setText(f" {n}" if n else "")
        self.btn_news.setIcon(icon("bell", self.colors()["accent"] if n or self.remote.update_available()
                                   else self.colors()["muted"]))
        if self.remote.update_available():
            v = self.remote.latest.get("version", "")
            if self.updater.supported():                 # installed app: download + verify in the background
                if self.updater.ready_path and self.updater.ready_version == v:
                    self._show_alert(tr("update_ready", v=v), "update_install")
                else:
                    self.updater.start_download()
            elif not self.alert.isVisible():
                self._show_alert(tr("update_banner", v=v), "update")

    def install_update(self):
        if self.engine.running:
            self.engine.stop()
            self._update_start_button()
        if self.updater.install(restart=True):
            self._update_on_close = False
            self.close()
            QApplication.instance().quit()
        elif self.updater.error:
            self._show_alert(tr("update_failed", e=self.updater.error), "update")

    def open_news(self):
        from .news import NewsDialog
        NewsDialog(self).exec()
        self._on_feed()

    def open_settings(self, page: str = ""):
        SettingsDialog(self, page).exec()

    def show_wizard(self):
        from .wizard import Wizard
        if Wizard(self).exec() and not self.engine.running:
            self.toggle_run()

    def apply_settings(self, p: Profile, net_changed: bool, lang_changed: bool):
        was = self.engine.running
        if was:
            self.engine.stop()
        self.profile = p
        self._save_profile()
        if hasattr(self.gameview, "set_look"):          # DLSS 5 view: the look changes live
            self.gameview.set_look(p.nr_style, p.nr_intensity, p.nr_skin)
        if hasattr(self.gameview, "set_view"):          # sharpening / latency / aspect / HUD: live too
            self.gameview.set_view(p.view_sharp, p.view_latency, p.view_aspect, p.view_hud)
            self.gameview._send(f"n {1 if p.neural else 0}")
        self._update_overlay_ui()
        self.apply_theme()
        self._update_translator()
        if net_changed:
            self.restart_server()
        if lang_changed:
            QMessageBox.information(self, APP_NAME, tr("restart_lang"))
        if was:
            self.toggle_run()

    def _make_server(self):
        st = self.settings
        ctx = None
        if st.https:
            try:
                from ..server.tls import ssl_context
                ctx = ssl_context(lan_ip())
            except Exception as e:  # noqa: BLE001
                st.https = False
                self._show_alert(tr("err_https", e=e))
        srv = SubtitleServer(st.port, st.pin, st.token, st.require_pin, ssl_context=ctx)
        srv.on_clients_changed = lambda n, names: self.bridge.clients.emit(n, names)
        return srv

    def _announce(self):
        threading.Thread(target=self.announcer.start, args=(lan_ip(), self.settings.port, self.settings.https,
                                                            self.settings.require_pin), daemon=True).start()

    def restart_server(self):
        old = self.server
        old.stop()
        self.server = self._make_server()
        self.server.lines, self.server.visible = old.lines, old.visible
        if not self.server.start():
            self._show_alert(tr("err_port", e=self.server.error), "network")
        else:
            self.alert.hide()
            self._announce()
        self._update_phone()
        self._on_clients(0, [])

    # ------------------------------------------------------------------ phone
    def phone_url(self) -> str:
        proto = "https" if self.settings.https else "http"
        return f"{proto}://{lan_ip()}:{self.settings.port}/"

    def _toggle_safe(self):
        self.settings.streamer_mode = not self.settings.streamer_mode
        self.settings.save()
        self._revealed = False
        self._update_phone()
        self._update_tiles()

    def _reveal_phone(self):
        """Streamer mode: show the QR code, address and PIN for 15 seconds."""
        self._revealed = True
        self._update_phone()
        QTimer.singleShot(15000, self._hide_phone)

    def _hide_phone(self):
        self._revealed = False
        self._update_phone()

    def _update_phone(self):
        url = self.phone_url()
        hide = self.settings.streamer_mode and not self._revealed
        self.qr.set_data(f"{url}?k={self.settings.token}")
        self.qr.setVisible(not hide)
        self.lbl_url.setText("•••.•••.•.••" if hide else url.rstrip("/"))
        self.btn_copy.setEnabled(not hide)
        self.lbl_pin.setText("••• •••" if hide else f"{self.settings.pin[:3]} {self.settings.pin[3:]}")
        self.lbl_streamer.setVisible(hide)
        self.btn_reveal.setVisible(hide)
        for w, v in ((self.chk_obs_place, getattr(self.profile, "obs_game", True)),
                     (self.chk_obs_orig, self.settings.obs_orig), (self.chk_obs_nobg, self.settings.obs_nobg)):
            w.blockSignals(True)
            w.setChecked(v)
            w.blockSignals(False)
        self.lbl_obs.setText(self.obs_url())

    def _copy_url(self):
        QGuiApplication.clipboard().setText(self.phone_url())
        self.btn_copy.setToolTip(tr("copied"))

    def _on_clients(self, n, names):
        self.lbl_clients.setText(tr("clients_n", n=n, names=", ".join(names)) if n else tr("clients_none"))

    # ------------------------------------------------------------------ run
    def toggle_run(self):
        if self.engine.running:
            self.engine.stop()
        else:
            if not self.ensure_game_setup():
                return
            self._save_profile()
            s = self.current_source()
            self.engine.start(s["ident"] if s and s["kind"] == "window" else None)
            self._on_status("running", "", "")
        self._update_start_button()

    def ensure_game_setup(self) -> bool:
        """Before the first start: the animated 'set up the subtitles in the game' step (must be confirmed)."""
        if self.settings.game_setup_done:
            return True
        from .game_setup import GameSetupDialog
        self.showNormal()
        self.raise_()
        if not GameSetupDialog(self, self.colors()["accent"]).exec():
            return False
        self.settings.game_setup_done = True
        self.settings.save()
        return True

    def _update_start_button(self):
        run = self.engine.running
        c = self.colors()
        self.btn_start.setText(tr("stop") if run else tr("start"))
        self.btn_start.setObjectName("danger" if run else "primary")
        self.btn_start.setIcon(icon("stop" if run else "play", "#ffffff" if run else c["accent_ink"], 16))
        self.btn_start.style().unpolish(self.btn_start)
        self.btn_start.style().polish(self.btn_start)

    def _err_text(self, code, fallback):
        if self.profile.source_kind == "device" and code in ("black", "no_signal"):
            return tr("err_card_black")
        return tr(ERR_KEYS[code]) if code in ERR_KEYS else fallback

    def _show_alert(self, text, topic=""):
        self._alert_topic = topic
        self.alert_text.setText(text)
        self.alert_help.setText(tr("report") if topic == "report" else tr("help"))
        self.alert.show()

    def _fetch_ocr_data(self):
        if getattr(self, "_ocr_dl", False):
            return
        self._ocr_dl = True
        self._show_alert(tr("ocr_downloading"))
        lang = self.profile.source_lang

        def run():
            from ..ocr.tesseract import download_tessdata
            try:
                download_tessdata(lang)
                self.bridge.ocr_ready.emit("")
            except Exception as e:  # noqa: BLE001
                self.bridge.ocr_ready.emit(str(e))
        threading.Thread(target=run, daemon=True).start()

    def _on_ocr_ready(self, err):
        self._ocr_dl = False
        if err:
            self._show_alert(tr("ocr_download_failed", e=err))
        else:
            self.alert.hide()
            if not self.engine.running:
                self.toggle_run()

    def _on_status(self, state, message, code):
        if code == "no_ocr_data":
            self._fetch_ocr_data()
            return
        self.status_pill.setText(tr(state) if state in ("running", "stopped", "waiting") else tr("waiting"))
        self.status_pill.setProperty("state", state)
        self.status_pill.style().unpolish(self.status_pill)
        self.status_pill.style().polish(self.status_pill)
        if message:
            self._show_alert(self._err_text(code, message), code)
        if state == "stopped":
            self.lbl_ovstate.hide()
        elif state in ("running", "stopped"):
            self.alert.hide()
        self.server.publish({"type": "status", "state": state, "message": self._err_text(code, message) if message else ""})
        self._update_start_button()

    def _on_engine_subtitle(self, msg):
        self.server.publish(msg)
        self.bridge.subtitle.emit(msg)

    def _refresh_history(self):
        self._hist_pending = False
        if getattr(self, "_history_dlg", None) is not None:
            self._history_dlg.refresh()

    def _on_learn(self, on):
        self.profile.learn_mode = on
        self._save_profile()

    def open_history(self):
        from .history import HistoryDialog
        if getattr(self, "_history_dlg", None) is None:
            self._history_dlg = HistoryDialog(self)
            self._history_dlg.finished.connect(lambda _r: setattr(self, "_history_dlg", None))
        self._history_dlg.refresh()
        self._history_dlg.show()
        self._history_dlg.raise_()

    def _on_subtitle(self, msg):
        if msg.get("type") != "line":
            return
        h = self.history.setdefault(msg["id"], {"_t": time.time()})
        h.update(msg)
        if len(self.history) > 3000:
            self.history.pop(next(iter(self.history)))
        if getattr(self, "_history_dlg", None) is not None and not getattr(self, "_hist_pending", False):
            self._hist_pending = True                     # refresh the open history at most twice a second
            QTimer.singleShot(500, self._refresh_history)
        self._log[msg["id"]] = msg
        for k in sorted(self._log)[:-3]:
            self._log.pop(k)
        c = self.colors()
        rows = []
        ids = sorted(self._log)
        for i in ids:
            m = self._log[i]
            last = i == ids[-1]
            label = m.get("zone_name") or (tr(f"zone_{m['zone']}") if m.get("zone") else m.get("speaker"))
            col_who = self._speaker_color(m.get("speaker")) if m.get("speaker") and not m.get("zone") else c["accent"]
            who = f'<span style="color:{col_who};font-weight:650">{escape(label)}</span>&nbsp; ' if label else ""
            size = 16 if last else 13
            col = c["text"] if last else c["muted"]
            rows.append(f'<div style="margin-bottom:6px">{who}<span style="font-size:{size}px;color:{col};'
                        f'font-weight:{600 if last else 450}">{escape(m["text"])}</span><br>'
                        f'<span style="font-size:12px;color:{c["muted"]}">{escape(m["original"])}</span></div>')
        self.lbl_log.setText("".join(rows))
        eng = {"argos": "Offline", "own": tr("history_own").capitalize(), "deepl": "DeepL", "google": "Google Cloud", "libre": "LibreTranslate",
               "none": "—"}.get(msg.get("engine"), msg.get("engine", ""))
        self.lbl_meta.setText(f"{eng} · {tr('latency')}: {msg.get('latency_ms', 0)} ms")
        self._metric_line(msg)

    HUES = [38, 205, 140, 330, 265, 15, 175, 85, 300, 230]      # same order as the phone page

    def _speaker_color(self, name: str) -> str:
        from PySide6.QtGui import QColor
        hues = self.__dict__.setdefault("_hues", {})
        k = name.lower()
        if k not in hues:
            used = set(hues.values())
            hues[k] = next((h for h in self.HUES if h not in used), self.HUES[len(hues) % len(self.HUES)])
        dark = self.settings.theme == "dark"
        return QColor.fromHsl(hues[k], int(255 * (0.75 if dark else 0.65)), int(255 * (0.66 if dark else 0.38))).name()

    OV_COLORS = {"ok": "#3fb950", "ok_textless": "#3fb950", "reading": "#3fb950", "no_subtitle": "#d29922", "covered": "#d29922",
                 "no_window": "#f85149", "error": "#f85149"}

    # ------------------------------------------------------------------ reading/translating core
    def _update_core(self):
        from .. import vit
        ok = vit.available()
        self.seg_core.set(0 if (self.profile.core == "vit" and ok) else 1)
        self.seg_core.buttons[0].setEnabled(ok)
        if not ok:
            self.lbl_core.setText(tr("core_vit_na"))
        elif self.profile.core == "vit":
            packs = sorted(p.stem.split("-")[-1] for p in vit.DATA.glob("shared-*-*.bin"))
            self.lbl_core.setText(tr("core_vit_on", n=len(packs)))
        else:
            self.lbl_core.setText(tr("core_sb_on"))

    def _on_core(self, i: int):
        want = "vit" if i == 0 else "subbridge"
        if want == self.profile.core:
            return
        was = self.engine.running
        if was:
            self.engine.stop()
        self.profile.core = want
        self._save_profile()
        self.engine.profile = self.profile
        self._update_core()
        if was:
            self.toggle_run()

    # ------------------------------------------------------------------ home page live numbers
    def _metrics_idle(self):
        self.m_sub.set("—", tr("m_sub_idle"))
        self.m_read.set("—", tr("m_read_idle"))
        self.m_lines.set("0", tr("m_lines_idle"))
        self._metric_view()

    def _metric_view(self):
        lat = getattr(self.gameview, "lat", None) if self.gameview else None
        if lat:
            avg = lat[0]
            self.m_view.set(f"{avg:.0f} ms", tr("m_view_sub", lo=f"{lat[1]:.0f}", hi=f"{lat[2]:.0f}", fps=f"{lat[4]:.0f}"),
                            "ok" if avg < 45 else "warn" if avg < 80 else "bad")
        else:
            self.m_view.set("—", tr("m_view_idle") if not self.gameview else tr("m_view_wait"))

    def _metric_line(self, msg):
        ms = int(msg.get("latency_ms") or 0)
        if ms > 0:
            self._lat_hist = (self._lat_hist + [ms])[-30:]
            s = sorted(self._lat_hist)
            med = s[len(s) // 2]
            self.m_sub.set(f"{med} ms", tr("m_sub_sub", n=len(s)), "ok" if med < 250 else "warn" if med < 600 else "bad")
        n = len(self.history)
        ready = sum(1 for h in self.history.values() if h.get("engine") in ("tm", "own", "vit"))
        self.m_lines.set(f"{n}", tr("m_lines_sub", p=round(100 * ready / n) if n else 0))

    def _stats_gpu(self):
        if telemetry.stats.enabled():
            try:
                from ..fgmodes import detect_gpu
                telemetry.stats.info("gpu", detect_gpu().vendor or "unknown")
            except Exception:  # noqa: BLE001
                pass

    def _on_stats(self, d):
        telemetry.stats.reading(d["fps"], d["ocr_ms"])
        self.m_read.set(f"{d['fps']:.0f} fps", tr("m_read_sub", ms=f"{d['ocr_ms']:.0f}"),
                        "ok" if d["fps"] >= 8 else "warn" if d["fps"] >= 3 else "bad")
        self.lbl_stats.setText(f"{d['fps']:.1f} {tr('fps')} · {tr('ocr_time')} {d['ocr_ms']:.0f} ms")
        self._show_ov_state(d.get("overlay"))

    def _show_ov_state(self, h):
        """Live line under the preview: does the overlay see a subtitle – and if not, why."""
        if h not in self.OV_COLORS:
            self.lbl_ovstate.hide()
            return
        self.lbl_ovstate.setText(f'<span style="color:{self.OV_COLORS[h]}">&#9679;</span>&nbsp; {tr("ov_" + h)}')
        self.lbl_ovstate.show()
        if h == "error" and not getattr(self, "_report_offered", False) and not self.alert.isVisible():
            self._report_offered = True                  # once per session: offer a one-click report
            self._show_alert(tr("report_offer"), "report")

    def open_report(self, note: str = ""):
        from .report_dialog import ReportDialog
        ReportDialog(self, note if isinstance(note, str) else "").exec()

    # ------------------------------------------------------------------ lifecycle
    # ------------------------------------------------------------------ VI Translator core (private build)
    def _vit_rect(self):
        gv = self.gameview
        if gv is not None and not getattr(gv, "closed", False):
            geo = gv._geometry() if hasattr(gv, "_geometry") else None
            if geo:
                if hasattr(gv, "_to_screen"):            # the worker view: any aspect mode
                    a, b = gv._to_screen(0, 0, geo), gv._to_screen(gv.w, gv.h, geo)
                    return a[0], a[1], b[0] - a[0], b[1] - a[1]
                ox, oy, s = geo
                return ox, oy, gv.w * s, gv.h * s
            try:
                if gv.isVisible():
                    g = gv.geometry()
                    p = self.profile
                    fw, fh = self.capture.source_size("device", p.device_id)
                    s = min(g.width() / fw, g.height() / fh)
                    pw, ph = fw * s, fh * s
                    return g.x() + (g.width() - pw) / 2, g.y() + (g.height() - ph) / 2, pw, ph
            except Exception:  # noqa: BLE001
                pass
            return None
        return self.engine.vit_rect()

    def _on_vit(self, url):
        if self._vit_overlay is not None:
            self._vit_overlay.stop()
            self._vit_overlay = None
        if url:
            from .. import vit
            self._vit_overlay = vit.make_overlay(url, self._vit_rect)

    def closeEvent(self, e):
        telemetry.stats.send(wait=True)
        if self._vit_overlay is not None:
            self._vit_overlay.stop()
            self._vit_overlay = None
        from ..updater import platform_key
        if getattr(self, "_update_on_close", True) and platform_key() == "windows" and self.updater.ready_path:
            self.updater.install(restart=False)          # Windows: install silently once the app is closed
        self.overlay.clear()
        self.phone_panel.close()
        if self.gameview:
            self.gameview.close()
        self._open_device(None)
        self.engine.shutdown()
        self.announcer.stop()
        self.server.stop()
        self._save_profile()
        super().closeEvent(e)

    def open_url(self, url):
        QDesktopServices.openUrl(QUrl(url))
