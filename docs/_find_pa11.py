import re
p = r"C:\Users\xiao1\Desktop\ELAB\kharon\docs\g431_ds.txt"
t = open(p, encoding="utf-8").read()
for m in list(re.finditer("PA11", t))[:8]:
    print("---")
    print(t[max(0, m.start() - 150):m.start() + 250].replace("\n", " | "))
