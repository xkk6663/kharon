import pymupdf
p=r"H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf"
doc=pymupdf.open(p)
page=doc[0]
pix=page.get_pixmap(matrix=pymupdf.Matrix(2.2,2.2))
pix.save(r"C:\Users\xiao1\Desktop\ELAB\kharon\docs\ct117e_page1.png")
print(pix.width,pix.height)
