"""Check a real export independently of the writer, using Python's standard library."""
import subprocess
import sys
import tempfile
from pathlib import Path
from xml.etree import ElementTree as ET
from zipfile import ZipFile

program = '''excel.write("report.xlsx", [
    {"Name": "  李 & <मीरा> 😀  ", "ID": 12345678901234567890, "Paid": true, "Amount": 1.25},
    {"Amount": -2, "Name": "=2+2", "ID": "0007", "Paid": false},
    {"ID": "last"}
], "Sales & Returns")
excel.write("columns.xlsx", [[none] * 16383 + ["last"]])
'''
binary = Path(sys.argv[1] if len(sys.argv) > 1 else "bin/glowlang").resolve()
with tempfile.TemporaryDirectory() as folder:
    root = Path(folder)
    (root / "export.glow").write_text(program, encoding="utf-8")
    subprocess.run([binary, "run", "export.glow"], cwd=root, check=True)
    with ZipFile(root / "report.xlsx") as book:
        assert book.testzip() is None
        parts = {name: ET.fromstring(book.read(name)) for name in book.namelist()}
        assert "[Content_Types].xml" in parts
        assert parts["_rels/.rels"][0].get("Target") == "xl/workbook.xml"
        assert parts["xl/_rels/workbook.xml.rels"][0].get("Target") == "worksheets/sheet1.xml"
        assert parts["xl/workbook.xml"].find(".//{*}sheet").get("name") == "Sales & Returns"
        sheet = parts["xl/worksheets/sheet1.xml"]
        assert sheet.find(".//{*}f") is None
        cells = {c.get("r"): (c.get("t"), "".join(c.itertext())) for c in sheet.findall(".//{*}c")}
        assert [cells[col + "1"][1] for col in "ABCD"] == ["Name", "ID", "Paid", "Amount"]
        assert cells["A2"] == ("inlineStr", "  李 & <मीरा> 😀  ")
        assert cells["B2"] == ("inlineStr", "12345678901234567890")
        assert cells["C2"] == ("b", "1") and cells["D2"] == ("n", "1.25")
        assert cells["A3"] == ("inlineStr", "=2+2") and cells["B3"] == ("inlineStr", "0007")
        assert cells["C3"] == ("b", "0") and cells["D3"] == ("n", "-2")
        assert "A4" not in cells and cells["B4"] == ("inlineStr", "last")
    with ZipFile(root / "columns.xlsx") as book:
        sheet = ET.fromstring(book.read("xl/worksheets/sheet1.xml"))
        assert sheet.find(".//{*}c").get("r") == "XFD1"
    if sys.platform == "linux":
        # A shared, mostly blank row needs little input memory. Copying every
        # cell would require at least 256 MiB before writing the first row.
        import resource

        def limit_data():
            _, hard = resource.getrlimit(resource.RLIMIT_DATA)
            cap = 192 * 1024 * 1024
            resource.setrlimit(resource.RLIMIT_DATA, (cap if hard < 0 else min(cap, hard), hard))

        (root / "large.glow").write_text(
            'excel.write("large.xlsx", [[none] * 256] * 65536)\n', encoding="utf-8")
        subprocess.run([binary, "run", "large.glow"], cwd=root, check=True, preexec_fn=limit_data)
        with ZipFile(root / "large.xlsx") as book:
            sheet = book.read("xl/worksheets/sheet1.xml")
            assert sheet.count(b"<row ") == 65536 and b'<row r="65536">' in sheet
print("XLSX export verified")
