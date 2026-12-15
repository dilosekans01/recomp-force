"""Generates the program's icon (requires Pillow): native/runtime/win/recomp-force.ico (the exe and its window),
tools/package/recomp-force.png (the AppImage and the macOS app) and the Android launcher icon
(native/android/app/src/main/res/mipmap-xxxhdpi/ic_launcher.png).

An original, simple emblem: a white Mech helmet with a wide blue visor on a navy disc ringed in the cyan of the game's
interface. Run from the repository root: python tools/dev/make_icon.py [--preview <png>]
"""
import os
import sys

from PIL import Image, ImageDraw, ImageFilter

SIZE = 1024  # drawn large, then downsampled for clean edges


def draw():
    image = Image.new('RGBA', (SIZE, SIZE), (0, 0, 0, 0))
    d = ImageDraw.Draw(image)
    c = SIZE // 2
    # Navy disc with a cyan ring and a thin inner line
    d.ellipse([24, 24, SIZE - 24, SIZE - 24], fill=(9, 22, 40, 255))
    d.ellipse([24, 24, SIZE - 24, SIZE - 24], outline=(56, 182, 236, 255), width=46)
    d.ellipse([92, 92, SIZE - 92, SIZE - 92], outline=(28, 84, 124, 255), width=10)

    # Helmet shell: a rounded dome over angular cheek plates, light armor gray
    shell = (226, 232, 238, 255)
    shade = (150, 162, 176, 255)
    d.ellipse([c - 290, c - 330, c + 290, c + 250], fill=shell)
    d.polygon([(c - 290, c - 40), (c + 290, c - 40), (c + 300, c + 150), (c + 210, c + 300),
               (c - 210, c + 300), (c - 300, c + 150)], fill=shell)
    # Shaded lower plates (the jaw) and a center ridge on the crown
    d.polygon([(c - 300, c + 150), (c - 210, c + 300), (c - 90, c + 300), (c - 150, c + 170)], fill=shade)
    d.polygon([(c + 300, c + 150), (c + 210, c + 300), (c + 90, c + 300), (c + 150, c + 170)], fill=shade)
    d.polygon([(c - 90, c + 300), (c + 90, c + 300), (c + 60, c + 240), (c - 60, c + 240)], fill=shade)
    d.polygon([(c - 46, c - 330), (c + 46, c - 330), (c + 30, c - 170), (c - 30, c - 170)], fill=shade)

    # Visor: a wide wraparound band, dark blue rim, bright blue glass with a highlight
    rim = [(c - 270, c - 120), (c + 270, c - 120), (c + 250, c + 60), (c + 120, c + 170),
           (c - 120, c + 170), (c - 250, c + 60)]
    d.polygon(rim, fill=(18, 46, 92, 255))
    glass = [(c - 236, c - 92), (c + 236, c - 92), (c + 218, c + 46), (c + 104, c + 136),
             (c - 104, c + 136), (c - 218, c + 46)]
    d.polygon(glass, fill=(40, 132, 230, 255))
    # lighter upper half of the glass
    d.polygon([(c - 236, c - 92), (c + 236, c - 92), (c + 226, c - 10), (c - 226, c - 10)], fill=(84, 176, 246, 255))
    # highlight streak
    d.polygon([(c - 200, c - 74), (c - 60, c - 74), (c - 130, c + 40), (c - 190, c + 40)], fill=(200, 238, 255, 210))

    # A soft cyan glow behind the visor's lower edge, then the image as drawn on top
    glow = Image.new('RGBA', (SIZE, SIZE), (0, 0, 0, 0))
    ImageDraw.Draw(glow).polygon(glass, fill=(80, 200, 255, 90))
    glow = glow.filter(ImageFilter.GaussianBlur(28))
    return Image.alpha_composite(glow, image)


def main():
    image = draw()
    if '--preview' in sys.argv:
        path = sys.argv[sys.argv.index('--preview') + 1]
        sheet = Image.new('RGBA', (256 + 64 + 32 + 16 + 40, 256), (40, 40, 40, 255))
        x = 0
        for s in (256, 64, 32, 16):
            sheet.alpha_composite(image.resize((s, s), Image.LANCZOS), (x, 0)); x += s + 10
        sheet.save(path)
        print('wrote', path)
        return
    out = os.path.join('native', 'runtime', 'win', 'recomp-force.ico')
    sizes = [(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)]
    image.resize((256, 256), Image.LANCZOS).save(out, sizes=sizes)
    png = os.path.join('tools', 'package', 'recomp-force.png')
    image.resize((512, 512), Image.LANCZOS).save(png)
    android = os.path.join('native', 'android', 'app', 'src', 'main', 'res', 'mipmap-xxxhdpi', 'ic_launcher.png')
    image.resize((512, 512), Image.LANCZOS).save(android)
    print('wrote', out, png, 'and', android)


if __name__ == '__main__':
    main()
