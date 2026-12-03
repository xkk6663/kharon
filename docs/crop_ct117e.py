from PIL import Image
p=r"C:\Users\xiao1\Desktop\ELAB\kharon\docs\ct117e_page2.png"
im=Image.open(p)
print(im.size)
im.crop((1400,1000,2450,1650)).resize((2100,1300)).save(r"C:\Users\xiao1\Desktop\ELAB\kharon\docs\ct117e_flash_i2c.png")
im.crop((300,300,1300,800)).resize((2000,1000)).save(r"C:\Users\xiao1\Desktop\ELAB\kharon\docs\ct117e_usb_led.png")
