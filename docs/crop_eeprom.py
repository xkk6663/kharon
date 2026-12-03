import pymupdf
doc=pymupdf.open(r"H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf")
page=doc[1]
rect=pymupdf.Rect(560,180,842,360)
pix=page.get_pixmap(matrix=pymupdf.Matrix(6,6), clip=rect)
pix.save(r"C:\Users\xiao1\Desktop\ELAB\kharon\docs\ct117e_eeprom_net.png")
print(pix.width,pix.height)
