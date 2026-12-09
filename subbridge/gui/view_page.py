"""Game View page: open/close the Game View and switch everything in it live (DLSS 5, sharpening, aspect / ultrawide,
latency mode, status panel), plus frame generation and the live numbers. Every change is saved to the profile and
sent to a running Game View at once; changes made in the Game View window (keys) show up here too."""
from __future__ import annotations

from PySide6.QtCore import Qt, QTimer
from PySide6.QtWidgets import (QButtonGroup, QComboBox, QFrame, QGridLayout, QHBoxLayout, QLabel, QPushButton,
                               QScrollArea, QVBoxLayout, QWidget)

from ..i18n import tr
from .apple import MetricCard, Switch, section


class Seg(QWidget):
    """Segmented control: one of n labelled buttons."""

    def __init__(self, labels: list[str], on_change):
        super().__init__()
        lay = QHBoxLayout(self)
        lay.setContentsMargins(0, 0, 0, 0)
        lay.setSpacing(0)
        self.group = QButtonGroup(self)
        self.buttons = []
        for i, text in enumerate(labels):
            b = QPushButton(text, objectName="seg", checkable=True)
            b.setCursor(Qt.PointingHandCursor)
            b.setProperty("pos", "first" if i == 0 else "last" if i == len(labels) - 1 else "mid")
            self.group.addButton(b, i)
            self.buttons.append(b)
            lay.addWidget(b)
        self.group.idClicked.connect(lambda i: on_change(i))

    def set(self, i: int):
        if 0 <= i < len(self.buttons):
            self.buttons[i].setChecked(True)

    def value(self) -> int:
        return self.group.checkedId()


def _row(group_lay: QVBoxLayout, title: str, sub: str, control: QWidget, first: bool = False) -> QLabel:
    if not first:
        sep = QFrame(objectName="rowSep")
        group_lay.addWidget(sep)
    w = QWidget()
    h = QHBoxLayout(w)
    h.setContentsMargins(16, 11, 16, 11)
    h.setSpacing(16)
    col = QVBoxLayout()
    col.setSpacing(2)
    col.addWidget(QLabel(title, objectName="rowTitle"))
    s = QLabel(sub, objectName="rowSub", wordWrap=True)
    col.addWidget(s)
    h.addLayout(col, 1)
    h.addWidget(control, 0, Qt.AlignVCenter)
    group_lay.addWidget(w)
    return s


def _group() -> tuple[QFrame, QVBoxLayout]:
    g = QFrame(objectName="group")
    v = QVBoxLayout(g)
    v.setContentsMargins(0, 2, 0, 2)
    v.setSpacing(0)
    return g, v


class ViewPage(QScrollArea):
    def __init__(self, main):
        super().__init__(widgetResizable=True)
        self.main = main
        self.setHorizontalScrollBarPolicy(Qt.ScrollBarAlwaysOff)
        body = QWidget()
        self.setWidget(body)
        v = QVBoxLayout(body)
        v.setContentsMargins(0, 0, 6, 0)
        v.setSpacing(12)

        head = QHBoxLayout()
        tcol = QVBoxLayout()
        tcol.setSpacing(2)
        tcol.addWidget(QLabel(tr("vp_title"), objectName="pageTitle"))
        tcol.addWidget(QLabel(tr("vp_sub"), objectName="pageSub", wordWrap=True))
        head.addLayout(tcol, 1)
        self.btn_open = QPushButton(tr("vp_open"), objectName="primary")
        self.btn_open.setCursor(Qt.PointingHandCursor)
        self.btn_open.setMinimumWidth(200)
        self.btn_open.clicked.connect(self._open_close)
        head.addWidget(self.btn_open, 0, Qt.AlignVCenter)
        v.addLayout(head)

        self.note = QLabel(objectName="small", wordWrap=True, textFormat=Qt.RichText)
        self.note.setOpenExternalLinks(False)
        self.note.linkActivated.connect(lambda _l: self.main.show_page("source"))
        v.addWidget(self.note)

        mrow = QHBoxLayout()
        mrow.setSpacing(12)
        self.m_lat, self.m_fps, self.m_mode = MetricCard(tr("m_view")), MetricCard(tr("vp_m_fps")), MetricCard(tr("vp_m_mode"))
        for m in (self.m_lat, self.m_fps, self.m_mode):
            mrow.addWidget(m, 1)
        v.addLayout(mrow)

        # picture
        v.addWidget(section(tr("vp_s_picture")))
        g, gl = _group()
        self.sw_dlss = Switch()
        self.sw_dlss.clicked.connect(self._changed)
        self.sub_dlss = _row(gl, "DLSS 5", tr("vp_dlss_sub"), self.sw_dlss, first=True)
        self.seg_sharp = Seg([tr(f"gv_sharp{i}") for i in range(4)], lambda _i: self._changed())
        _row(gl, tr("gv_sharp"), tr("vp_sharp_sub"), self.seg_sharp)
        self.seg_aspect = Seg([tr(f"vp_aspect{i}") for i in range(4)], lambda _i: self._changed())
        self.sub_aspect = _row(gl, tr("vp_aspect"), tr("vp_aspect_sub"), self.seg_aspect)
        v.addWidget(g)

        # motion and latency
        v.addWidget(section(tr("vp_s_motion")))
        g, gl = _group()
        from .. import fgmodes
        self.fi = fgmodes.info()
        fgw = QWidget()
        fgl = QHBoxLayout(fgw)
        fgl.setContentsMargins(0, 0, 0, 0)
        fgl.setSpacing(8)
        self.cmb_fg = QComboBox()
        for k in self.fi.choices():
            self.cmb_fg.addItem(tr(f"fg_{k}") if k != "off" else tr("fg_offopt"), k)
        self.cmb_fgx = QComboBox()
        for m in (2, 3, 4):
            self.cmb_fgx.addItem(f"{m}×", m)
        self.cmb_fg.setMinimumWidth(230)
        fgl.addWidget(self.cmb_fg)
        fgl.addWidget(self.cmb_fgx)
        self.cmb_fg.activated.connect(lambda _i: self._fg_changed())
        self.cmb_fgx.activated.connect(lambda _i: self._fg_changed())
        self.sub_fg = _row(gl, tr("fg_mode"), tr("vp_fg_sub"), fgw, first=True)
        self.seg_lat = Seg([tr("vp_lat0"), tr("vp_lat1")], lambda _i: self._changed())
        self.sub_lat = _row(gl, tr("vp_lat"), tr("vp_lat_sub"), self.seg_lat)
        self.btn_reopen = QPushButton(tr("vp_reopen"))
        self.btn_reopen.clicked.connect(self._reopen)
        self.btn_reopen.hide()
        gl.addWidget(self.btn_reopen, 0, Qt.AlignRight)
        v.addWidget(g)

        # on screen
        v.addWidget(section(tr("vp_s_screen")))
        g, gl = _group()
        self.sw_hud = Switch()
        self.sw_hud.clicked.connect(self._changed)
        _row(gl, tr("gv_hud"), tr("vp_hud_sub"), self.sw_hud, first=True)
        v.addWidget(g)

        # keys
        v.addWidget(section(tr("vp_s_keys")))
        g, gl = _group()
        grid = QGridLayout()
        grid.setContentsMargins(16, 12, 16, 12)
        grid.setHorizontalSpacing(10)
        grid.setVerticalSpacing(8)
        keys = [("F1", tr("vp_k_hud")), ("D", "DLSS 5"), ("S", tr("gv_sharp")), ("U", tr("vp_aspect")),
                ("L", tr("vp_lat")), ("F / F11", tr("vp_k_full")), ("Esc", tr("vp_k_close"))]
        for i, (k, what) in enumerate(keys):
            r, c = divmod(i, 2)
            chip = QLabel(k, objectName="keyChip", alignment=Qt.AlignCenter)
            chip.setMinimumWidth(56)
            grid.addWidget(chip, r, c * 2)
            grid.addWidget(QLabel(what, objectName="muted"), r, c * 2 + 1)
        grid.setColumnStretch(1, 1)
        grid.setColumnStretch(3, 1)
        gl.addLayout(grid)
        v.addWidget(g)
        v.addStretch(1)

        self._fg_pending = False
        self.timer = QTimer(self, interval=1000, timeout=self.refresh)
        self.timer.start()
        self.refresh()

    # ------------------------------------------------------------------ state
    def _nrview(self):
        from .. import neural
        gv = self.main.gameview
        return gv if isinstance(gv, neural.NrView) and not getattr(gv, "closed", False) else None

    def recolor(self, c: dict):
        for sw in (self.sw_dlss, self.sw_hud):
            sw.set_colors(c["accent"], c["line"] if c["bg"] < "#8" else "#d1d1d6")

    def refresh(self):
        if not self.isVisible() and getattr(self, "_shown_once", False):
            return
        self._shown_once = True
        from .. import neural
        p = self.main.profile
        gv = self.main.gameview
        nv = self._nrview()
        st = nv.state if nv else {}
        is_card = p.source_kind == "device" and bool(self.main.devices.sessions.get(p.device_id))
        vulkan = neural.view_available()
        dlss_ok = neural.available()

        self.btn_open.setText(tr("vp_close") if gv else tr("vp_open"))
        self.btn_open.setEnabled(bool(gv) or is_card)
        if not is_card:
            self.note.setText(tr("vp_note_card"))
        elif not vulkan:
            self.note.setText(tr("vp_note_classic"))
        else:
            self.note.setText("")
        self.note.setVisible(bool(self.note.text()))

        for w, val in ((self.sw_dlss, bool(st.get("n", p.neural))), (self.sw_hud, bool(st.get("h", p.view_hud)))):
            w.blockSignals(True)
            w.setChecked(val)
            w.blockSignals(False)
        self.sw_dlss.setEnabled(vulkan and dlss_ok)
        self.sub_dlss.setText(tr("vp_dlss_sub") if dlss_ok else tr("vp_dlss_setup"))
        self.seg_sharp.set(int(st.get("s", p.view_sharp)))
        self.seg_aspect.set(int(st.get("a", p.view_aspect)))
        lsfg = p.framegen in ("auto", "lsfg") and self.fi.resolve(p.framegen) == "lsfg"
        self.seg_lat.set(int(st.get("l", p.view_latency)))
        self.seg_lat.setEnabled(vulkan and not lsfg)
        self.sub_lat.setText(tr("vp_lat_sub") if not lsfg else tr("vp_lat_fg"))
        for w in (self.seg_sharp, self.seg_aspect, self.sw_hud):
            w.setEnabled(vulkan)
        self.cmb_fg.setCurrentIndex(max(0, self.cmb_fg.findData(p.framegen)))
        self.cmb_fgx.setCurrentIndex(max(0, self.cmb_fgx.findData(p.fg_multiplier)))
        self.cmb_fgx.setEnabled("lsfg" in self.fi.choices() and p.framegen in ("auto", "lsfg"))
        self.btn_reopen.setVisible(self._fg_pending and gv is not None)

        if nv and nv.lat:
            avg, lo, hi, game, card = nv.lat
            self.m_lat.set(f"{avg:.0f} ms", tr("m_view_sub", lo=f"{lo:.0f}", hi=f"{hi:.0f}", fps=f"{card:.0f}"),
                           "ok" if avg < 45 else "warn" if avg < 80 else "bad")
            self.m_fps.set(f"{game:.0f} fps", tr("vp_m_fps_sub", card=f"{card:.0f}"))
        else:
            self.m_lat.set("—", tr("vp_m_open") if not gv else tr("vp_m_lat_na") if lsfg else tr("m_view_wait"))
            self.m_fps.set("—", tr("vp_m_open") if not gv else "")
        mode = "DLSS 5" if (nv and st.get("n", p.neural)) or (not nv and p.neural and dlss_ok) else tr("vp_native")
        fgk = self.fi.resolve(p.framegen)
        fg = f" + FG {p.fg_multiplier}×" if fgk == "lsfg" else "" if fgk == "off" else f" + {tr('fg_' + fgk)}"
        self.m_mode.set(mode + fg, tr(f"vp_aspect{int(st.get('a', p.view_aspect))}") + " · " +
                        tr(f"gv_sharp{int(st.get('s', p.view_sharp))}").lower())

    # ------------------------------------------------------------------ actions
    def _changed(self, *_):
        p = self.main.profile
        p.neural = self.sw_dlss.isChecked()
        p.view_sharp = max(0, self.seg_sharp.value())
        p.view_aspect = max(0, self.seg_aspect.value())
        p.view_latency = max(0, self.seg_lat.value())
        p.view_hud = self.sw_hud.isChecked()
        self.main._save_profile()
        nv = self._nrview()
        if nv:
            nv._send(f"n {1 if p.neural else 0}")
            nv.set_view(p.view_sharp, p.view_latency, p.view_aspect, p.view_hud)
            nv.state.update({"n": int(p.neural), "s": p.view_sharp, "l": p.view_latency, "a": p.view_aspect,
                             "h": int(p.view_hud)})
        self.refresh()

    def _fg_changed(self):
        p = self.main.profile
        p.framegen = self.cmb_fg.currentData()
        p.fg_multiplier = self.cmb_fgx.currentData()
        self.main._save_profile()
        self._fg_pending = self.main.gameview is not None   # takes effect when the Game View opens again
        self.refresh()

    def _close_view(self):
        gv = self.main.gameview
        nv = self._nrview()
        if nv:
            nv._send("q")
        elif gv is not None:
            gv.close()
            self.main.gameview = None

    def _open_close(self):
        if self.main.gameview is not None:
            self._close_view()
            QTimer.singleShot(900, self.refresh)
        else:
            self.main._launch_skip = True                # this page already holds every choice
            try:
                self.main.open_gameview()
            finally:
                self.main._launch_skip = False
            self._fg_pending = False
            QTimer.singleShot(300, self.refresh)

    def _reopen(self):
        self._close_view()
        self._fg_pending = False

        def again(tries=[0]):
            if self.main.gameview is not None and tries[0] < 20:
                tries[0] += 1
                self.main._card_watch()
                QTimer.singleShot(250, again)
                return
            self._open_close()
        QTimer.singleShot(600, again)
