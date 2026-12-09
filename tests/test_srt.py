from subbridge.srt import to_srt


def test_srt_timing_and_numbering():
    rows = [{"_t": 100.0, "text": "Szia!", "speaker": "Lucia"}, {"_t": 102.0, "text": "Mi a helyzet?"},
            {"_t": 200.0, "text": ""}]
    s = to_srt(rows)
    assert s.startswith("1\n00:00:00,000 --> 00:00:01,500\nLucia: Szia!\n")
    assert "2\n00:00:02,000 --> 00:00:03,565\nMi a helyzet?" in s
    assert "3\n" not in s
