import pymupdf
p=r"H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf"
doc=pymupdf.open(p)
print("pages",doc.page_count)
for i,page in enumerate(doc):
    t=page.get_text()
    print(f"--- page {i+1} ---")
    for line in t.splitlines():
        if any(k in line.upper() for k in ["DAP","SWD","UART","USART","CDC","DEBUG","下载","调试"]):
            print(line)
