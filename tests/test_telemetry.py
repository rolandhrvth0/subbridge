from subbridge import telemetry
from subbridge.config import AppSettings


def test_off_by_default_and_collects_nothing():
    st = AppSettings()
    assert st.telemetry is False and st.telemetry_asked is False and st.telemetry_id == ""
    telemetry.attach(st)
    telemetry.stats.line("tm")
    telemetry.stats.latency_ms(30)
    assert telemetry.stats.lines == {} and telemetry.stats.latency == []


def test_on_then_off_forgets_id_and_data():
    st = AppSettings()
    telemetry.attach(st)
    telemetry.set_enabled(st, True)
    assert st.telemetry and st.telemetry_asked and len(st.telemetry_id) == 32
    telemetry.stats.line("tm")
    telemetry.stats.line("tm")
    telemetry.stats.line("argos")
    telemetry.stats.latency_ms(28.5)
    p = telemetry.stats.payload()
    assert p["lines"] == {"tm": 2, "argos": 1} and p["latency_ms"]["n"] == 1
    # only numbers, names of sources/modes and coarse system facts: no free text from the game
    allowed = {"v", "id", "app", "os", "os_ver", "arch", "minutes", "lang", "modes", "lines", "latency_ms",
               "ocr_ms", "read_fps"}
    assert set(p) <= allowed
    telemetry.set_enabled(st, False)
    assert not st.telemetry and st.telemetry_id == "" and telemetry.stats.lines == {}
