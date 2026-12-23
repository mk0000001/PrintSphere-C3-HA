from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "custom_components/printsphere_bridge"))
import builder

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "printsphere"
    root.mkdir()
    target = root / "github.yaml"
    builder.prepare(tmp)
    assert not target.exists()
    (root / ".github-sync").touch()
    source = Path("esphome/printsphere/device.yaml").read_text("utf8")
    local = source.replace("homeassistant.invalid", "example.org").replace("a1_000000000000002", "printer_b")
    (root / "device.yaml").write_text(local, encoding="utf8")
    (root / "secrets.yaml").write_text("unchanged")
    builder.prepare(tmp)
    result = target.read_text("utf8")
    assert "example.org" in result and "printer_b" in result
    release = next(root.glob("ps_*"))
    assert "printer_b" in (release / "printsphere_settings.h").read_text("utf8")
    assert (release / "components/printsphere_image/__init__.py").is_file()
    assert (release / "fonts/Roboto-Regular.ttf").is_file()
    assert release.name in result
    builder.prepare(tmp)
    assert target.read_text("utf8") == result
    assert (root / "secrets.yaml").read_text() == "unchanged"
    assert (root / "device.yaml").read_text("utf8") == local
    try:
        builder.prepare(tmp, root / "missing")
    except FileNotFoundError:
        assert target.read_text("utf8") == result
    else:
        raise AssertionError()
print("ESPHome project sync passed")
