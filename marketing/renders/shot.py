"""One new picture, composed from the command line: the real case with any firmware
screen, a few props, a ground and a camera angle. For a picture made for one post
or page, without writing a scene in scenes.py.

Run from the repo root:
    blender -b -P marketing/renders/shot.py -- --screen 16_dice --color blue \\
        --ground linen --props dice=3 --angle three-quarter --out /tmp/dice.png

--screen   a name in firmware/docs/screens (no .png), or the path of any 240x320 PNG,
           such as a fresh simulator screenshot
--color    orange | black | blue | white
--ground   linen | slate
--props    comma-separated: dice=N, card, card_partial, card_blank, cable, laptop,
           device=<color>:<screen> (a second Goldfish)
--angle    three-quarter | top | close | low
--rz       the device's turn in degrees (default: a few degrees from --seed)
--seed     places the props; the same seed gives the same picture
Env: SAMPLES (default 128), PCT (default 100: 1600x1200)
"""
import os, sys, math, random, argparse

ap = argparse.ArgumentParser(prog="shot.py")
ap.add_argument("--screen", default="1_home")
ap.add_argument("--color", default="orange", choices=["orange", "black", "blue", "white"])
ap.add_argument("--ground", default="linen", choices=["linen", "slate"])
ap.add_argument("--props", default="")
ap.add_argument("--angle", default="three-quarter", choices=["three-quarter", "top", "close", "low"])
ap.add_argument("--rz", type=float)
ap.add_argument("--seed", type=int, default=1)
ap.add_argument("--out", required=True)
args = ap.parse_args(sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else [])

os.environ["ONLY"] = "none"            # load scenes.py's pieces, render none of its scenes
os.environ["OUT"] = os.path.dirname(os.path.abspath(args.out))
os.environ.setdefault("SAMPLES", "128")
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from scenes import *                   # noqa: E402,F401,F403

COLORS = {"orange": SIGNAL, "black": GRAPHITE, "blue": BLUE, "white": BONE}
rnd = random.Random(args.seed)

clear_scene()
if args.ground == "slate":
    world((0.5, 0.5, 0.52, 1), 0.4); ground(slate_mat())
else:
    world((0.75, 0.72, 0.68, 1), 0.5); ground(linen_mat())

rz = math.radians(args.rz if args.rz is not None else rnd.uniform(-12, 12))
dev = device("dev_main", COLORS[args.color], args.screen, (-1.2, 0.5, UP), (0, 0, rz))

# props go to the device's right, in free spots
spots = [(4.4, 2.6), (6.0, -0.2), (3.8, -2.4), (7.6, 2.4), (7.4, -3.0)]
rnd.shuffle(spots)
for prop in [p.strip() for p in args.props.split(",") if p.strip()]:
    name, _, val = prop.partition("=")
    if name == "dice":
        for _ in range(int(val or 1)):
            x, y = spots.pop()
            die((x, y), math.radians(rnd.uniform(-60, 60)), face=rnd.randint(1, 6))
    elif name in ("card", "card_partial", "card_blank"):
        image = {"card": "word_card.png", "card_partial": "word_card_partial.png",
                 "card_blank": "word_card_blank.png"}[name]
        seed_card((5.4, -3.2, 0), math.radians(rnd.uniform(-12, 12)), image)
    elif name == "cable":
        usb_cable(dev, [(-2.5, -9), (-9, -12), (-20, -11)])
    elif name == "laptop":
        laptop((1.5, 25, 0), math.radians(-4))
    elif name == "device":
        color, _, screen = val.partition(":")
        device("dev_second", COLORS[color], screen or "1_home", (5.0, 2.4, UP),
               (0, 0, math.radians(rnd.uniform(-14, 14))))
    else:
        sys.exit(f"unknown prop: {prop}")

area("window", (-40, -10, 35), 35, 60000, (1.0, 0.96, 0.9))
area("rim", (25, 35, 20), 20, 14000, (0.9, 0.95, 1.0))
fname = os.path.basename(args.out)
if args.angle == "top":
    top_down(fname, (1.6, 0), 32, lens=50)
elif args.angle == "close":
    cam_data.dof.aperture_fstop = 2.8
    shoot(fname, (1.5, -11, 9), (-1.0, 0.3, 1.0), (-1.2, 0.5, 1.7), lens=85)
elif args.angle == "low":
    cam_data.dof.aperture_fstop = 3.2
    shoot(fname, (4, -21, 8), (1.6, 0.6, 1.4), (-1.2, 0.5, 1.7), lens=55)
else:
    cam_data.dof.aperture_fstop = 3.5
    shoot(fname, (6, -20, 14), (1.5, 0, 0.8), (-1.2, 0.5, 1.7), lens=60)
