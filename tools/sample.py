import sys
sys.path.insert(0, '/storage/Users/currentUser/WorkBuddy/piik/tools')
from pngcrop import read_png, unfilter

def px(path, pts):
    w, h, bd, ct, raw = read_png(path)
    bpp = {2: 3, 6: 4}[ct]
    pixels, stride = unfilter(raw, w, h, bpp)
    for (x, y, label) in pts:
        o = y * stride + x * bpp
        r, g, b = pixels[o], pixels[o+1], pixels[o+2]
        print(f'{label:22s} ({x},{y}) #{r:02X}{g:02X}{b:02X}')

px('/storage/Users/currentUser/WorkBuddy/piik/outputs/screenshots/pc_01_home.png', [
    (1464, 633, 'primary blue'),
    (1560, 640, 'dark panel bg'),
    (1560, 100, 'panel top'),
    (60, 400, 'page bg'),
    (1150, 1140, 'sofa orange'),
    (1600, 1180, 'sofa seat'),
    (1500, 1490, 'accent dot?'),
])
print('--- dark phone ---')
px('/storage/Users/currentUser/WorkBuddy/piik/outputs/screenshots/phone_04_dark.png', [
    (100, 600, 'page bg dark'),
    (240, 470, 'dark panel'),
    (400, 300, 'panel2'),
    (240, 900, 'card bg dark'),
])