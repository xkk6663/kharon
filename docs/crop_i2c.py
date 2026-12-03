import pymupdf
p=r"H:\2026\DP2025_ES\SCH_CT117E_M4_V1.2.pdf"
doc=pymupdf.open(p)
page=doc[1]
print(page.rect)
# crop top-left area of page (A4 ~842x595 points)
for name,rect in {"tl":pymupdf.Rect(0,0,430,300),"i2c":pymupdf.Rect(0,40,430,220)}.items():
    pix=page.get_pixmap(matrix=pymupdf.Matrix(5,5), clip=rect)
    pix.save(rf"C:\Users\xiao1\Desktop\ELAB\kharon\docs\ct117e_{name}.png")
    print(name,pix.width,pix.height)
