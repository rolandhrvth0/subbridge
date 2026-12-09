"""The first-start question about anonymous usage statistics. Both answers are equally easy; nothing is preselected
and nothing is sent unless the user says yes (it can be changed any time in Settings -> General)."""
from __future__ import annotations

from PySide6.QtCore import Qt
from PySide6.QtWidgets import QDialog, QHBoxLayout, QLabel, QPushButton, QVBoxLayout

from .. import telemetry
from ..i18n import tr


def ask_statistics(parent, settings) -> bool:
    d = QDialog(parent)
    d.setWindowTitle(tr("stat_title"))
    d.setModal(True)
    d.setMinimumWidth(520)
    v = QVBoxLayout(d)
    v.setContentsMargins(28, 24, 28, 20)
    v.setSpacing(10)
    v.addWidget(QLabel(tr("stat_title"), objectName="h2"))
    body = QLabel(tr("stat_body"), wordWrap=True)
    body.setTextFormat(Qt.RichText)
    v.addWidget(body)
    v.addWidget(QLabel(tr("stat_later"), objectName="small", wordWrap=True))
    row = QHBoxLayout()
    row.addStretch(1)
    no = QPushButton(tr("stat_no"))
    yes = QPushButton(tr("stat_yes"))
    no.setAutoDefault(False)
    yes.setAutoDefault(False)
    no.clicked.connect(d.reject)
    yes.clicked.connect(d.accept)
    row.addWidget(no)
    row.addWidget(yes)
    v.addSpacing(6)
    v.addLayout(row)
    on = d.exec() == QDialog.Accepted
    telemetry.set_enabled(settings, on)
    settings.save()
    return on
