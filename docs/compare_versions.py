import pymupdf
for v in ("V1.1","V1.2"):
    doc=pymupdf.open(rf"H:\2026\DP2025_ES\SCH_CT117E_M4_{v}.pdf")
    print("===",v,"pages",doc.page_count)
    for i,page in enumerate(doc):
        t=page.get_text()
        hits=[l for l in t.splitlines() if any(k in l.upper() for k in ["NOR","U9","SPI_CS","J19","J20","M24C02"])]
        if hits:
            print("page",i+1,hits[:20])
