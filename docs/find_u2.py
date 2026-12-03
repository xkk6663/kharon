import pymupdf
doc=pymupdf.open(r"H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf")
page=doc[1]
for w in page.get_text("words"):
    if "M24C02" in w[4] or w[4] in ("PB6","PB7","SDA","SCL"):
        print(w[:5])
