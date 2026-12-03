import pymupdf
p=r"H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf"
doc=pymupdf.open(p)
for i in [0,2]:
    page=doc[i]
    print(f"=== page {i+1} ===")
    t=page.get_text()
    lines=t.splitlines()
    for j,l in enumerate(lines):
        if "DAP" in l.upper() or "USART1" in l.upper() or "SWD" in l.upper():
            print(j, repr(l))
