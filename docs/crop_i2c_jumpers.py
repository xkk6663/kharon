import pymupdf
doc=pymupdf.open(r"H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf")
page=doc[1]
rect=pymupdf.Rect(395,185,530,280)
pix=page.get_pixmap(matrix=pymupdf.Matrix(12,12), clip=rect)
pix.save(r"C:\Users\xiao1\Desktop\ELAB\kharon\docs\ct117e_i2c_jumpers.png")
print(pix.width,pix.height)
