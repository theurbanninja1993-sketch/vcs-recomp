#!/usr/bin/env python3
"""The controllers' button pictures of both games, drawn from scratch.

make_prompts.py [preview.png]: writes games/{lcs,vcs}/prompts/<set>/button_<name>.png
(256 x 256, for every host button and for moving a stick; ps2_prompt_art.cpp draws with them) and the
same art under the games' texture names and as the settings menu's previews.
Shapes are paths in a 100 x 100 box, the right-hand ones mirrored. Needs Pillow
and DejaVu Sans Bold (/usr/share/fonts). The keyboard's keycaps are drawn by the
runtime, the mouse here; the controller diagram (894ac6.. / 955f57..) is AL2009man's.
"""
import math, pathlib, sys
from PIL import Image, ImageDraw, ImageFont, ImageChops
S=1024; K=S/100
F="/usr/share/fonts/TTF/DejaVuSans-Bold.ttf"
def bez(p,n=24):
    out=[]
    for seg in p:
        if len(seg)==1: out.append(seg[0]); continue
        a=out[-1]
        for i in range(1,n+1):
            t=i/n; P=[a]+list(seg)
            while len(P)>1: P=[((1-t)*x[0]+t*y[0],(1-t)*x[1]+t*y[1]) for x,y in zip(P,P[1:])]
            out.append(P[0])
    return out
L=lambda x,y:[(x,y)]
Q=lambda a,b,c,d:[(a,b),(c,d)]
C=lambda *v:[(v[0],v[1]),(v[2],v[3]),(v[4],v[5])]
SH={
 # PlayStation: L1 a low bar rounded on the outside, L2 a tall trigger flaring to its lower edge
 'ps1':[L(3,60),C(3,36,14,27,36,27),L(88,27),Q(97,27,97,36),L(97,64),Q(97,73,88,73),L(12,73),Q(3,73,3,64)],
 'ps2':[L(4,82),C(5,52,14,7,44,7),L(76,7),Q(92,7,93,24),L(96,82),Q(96,93,85,93),L(15,93),Q(4,93,4,82)],
 # Xbox: LB a wing falling away to the outside, LT a curved trigger
 'xb1':[L(3,70),C(4,46,24,29,54,27),L(90,25),Q(97,25,97,32),L(97,60),Q(97,67,90,67),L(46,68),C(32,68,24,72,14,77),Q(3,80,3,70)],
 'xb2':[L(15,92),C(4,92,3,86,5,78),C(10,56,22,30,34,16),C(46,2,92,4,92,32),L(94,82),Q(94,92,84,92)],
 # Switch: L a slim bar with a round outer corner, ZL a deeper one
 'sw1':[L(3,66),C(3,38,16,30,42,30),L(91,30),Q(97,30,97,36),L(97,64),Q(97,70,91,70),L(8,70),Q(3,70,3,66)],
 'sw2':[L(4,78),C(4,32,22,14,54,14),L(88,14),Q(96,14,96,22),L(96,78),Q(96,87,87,87),L(13,87),Q(4,87,4,78)],
}
def mask(pts,right): 
    m=Image.new('L',(S,S),0); ImageDraw.Draw(m).polygon([((100-x if right else x)*K,y*K) for x,y in pts],fill=255); return m
def erode(m,px): # round: a pixel stays when the whole circle around it is inside
    out=m
    for ring in (px,px*.5):
        for a in range(0,360,10): out=ImageChops.darker(out,ImageChops.offset(m,round(ring*K*math.cos(math.radians(a))),round(ring*K*math.sin(math.radians(a)))))
    return out
def grad(top,bot):
    g=Image.new('RGB',(1,S)); [g.putpixel((0,y),tuple(int(a+(b-a)*y/S) for a,b in zip(top,bot))) for y in range(S)]; return g.resize((S,S))
RIM=grad((196,204,218),(112,121,138)); BODY=grad((66,73,86),(24,28,35)); W=(242,245,250)
# DualSense: white keys, grey symbols
WRIM=grad((158,165,178),(112,119,132)); WBODY=grad((255,255,255),(222,226,233)); GREY=(84,90,101)
def body(m,rim=5,white=False):
    im=Image.new('RGBA',(S,S)); im.paste(WRIM if white else RIM,(0,0),m); im.paste(WBODY if white else BODY,(0,0),erode(m,rim)); return im
def text(im,s,size,cx=50,cy=50,col=W,maxw=66):
    f=ImageFont.truetype(F,int(size*K)); b=f.getbbox(s)
    if b[2]-b[0]>maxw*K: f=ImageFont.truetype(F,int(size*K*maxw*K/(b[2]-b[0]))); b=f.getbbox(s)
    ImageDraw.Draw(im).text((cx*K-(b[0]+b[2])/2,cy*K-(b[1]+b[3])/2),s,font=f,fill=col)
def shoulder(shape,label,right):
    im=body(mask(bez(SH[shape]),right)); one=shape[-1]=='1'
    text(im,label,(27 if shape=='xb1' else 31) if one else 40,50+(-1 if right else 1)*(7 if shape=='xb1' else 2 if one else 3),{'xb1':48,'xb2':54}.get(shape,50 if one else 52),maxw=60); return im
def disc(r=47): m=Image.new('L',(S,S),0); ImageDraw.Draw(m).ellipse([(50-r)*K]*2+[(50+r)*K]*2,fill=255); return m
def face(label,col,ps=None,white=False):
    im=body(disc(),5,white); d=ImageDraw.Draw(im)
    if ps is None: text(im,label,54,50,50,col); return im
    w=int(8.5*K); r=20
    def line(p): 
        p=[(x*K,y*K) for x,y in p]; d.line(p,fill=col,width=w,joint='curve'); [d.ellipse([x-w/2,y-w/2,x+w/2,y+w/2],fill=col) for x,y in p]
    if ps=='x': line([(50-r,50-r),(50+r,50+r)]); line([(50+r,50-r),(50-r,50+r)])
    if ps=='o': d.ellipse([(50-r-5)*K]*2+[(50+r+5)*K]*2,outline=col,width=w)
    if ps=='s': line([(50-r,50-r),(50+r,50-r),(50+r,50+r),(50-r,50+r),(50-r,50-r)])
    if ps=='t': line([(50,24),(50+25,66),(50-25,66),(50,24)])
    return im
def stick(label):
    im=body(disc(),4); im.paste(RIM,(0,0),disc(36)); im.paste(BODY,(0,0),disc(32)); text(im,label,36,maxw=46); return im
ANG={'u':0,'l':90,'d':180,'r':270}
LIT=grad((255,255,255),(214,220,230)); MARK=grad((104,110,122),(80,86,97)) # the direction meant, on dark and on white keys
def poly(p):
    m=Image.new('L',(S,S),0); ImageDraw.Draw(m).polygon([(x*K,y*K) for x,y in p],fill=255); return m
def cross(w,r,e):
    m=Image.new('L',(S,S),0); d=ImageDraw.Draw(m)
    for b in ((50-w,e,50+w,100-e),(e,50-w,100-e,50+w)): d.rounded_rectangle([v*K for v in b],r*K,fill=255)
    return m
def dpad(a,kind):
    """The pad as the controller has it; the direction meant is lit."""
    if kind in ('ps','white'): # four separate keys, each pointing to the middle
        rim,on,off=(WRIM,MARK,WBODY) if kind=='white' else (RIM,LIT,BODY)
        key=poly(bez([L(36,7),Q(36,3,40,3),L(60,3),Q(64,3,64,7),L(64,29),Q(64,31,62.5,32.5),L(52,43.5),Q(50,45.5,48,43.5),L(37.5,32.5),Q(36,31,36,29)]))
        im=Image.new('RGBA',(S,S))
        for k,g in ANG.items():
            m=key.rotate(g); im.paste(WBODY if k==a and kind=='white' else rim,(0,0),m); im.paste(on if k==a else off,(0,0),erode(m,4.5 if k==a and kind=='white' else 3.5))
        return im
    if kind=='xbox': # a cross on a round dish
        im=body(disc(48),4); c=cross(13,4,13); im.paste(RIM,(0,0),c); im.paste(grad((92,100,115),(52,58,69)),(0,0),erode(c,3)); arm=(37,13,63,42)
    else:
        c=cross(16,6,4); im=body(c,4.5); arm=(34,4,66,40)
    m=Image.new('L',(S,S),0); ImageDraw.Draw(m).rounded_rectangle([v*K for v in arm],4*K,fill=255)
    im.paste(LIT,(0,0),erode(m,3 if kind=='xbox' else 4.5).rotate(ANG[a])); return im
def move(label, ways):
    """A stick to move, not to click: its letter, and arrows the ways to push it."""
    im=body(disc(30),4.5); text(im,label,45)
    arrow=poly(bez([L(36.5,15),Q(33,18.5,38,18.5),L(62,18.5),Q(67,18.5,63.5,15),L(52.5,3),Q(50,0.5,47.5,3)]))
    for a in ways:
        m=arrow.rotate(ANG[a]); im.paste(RIM,(0,0),m); im.paste(LIT,(0,0),erode(m,2.5))
    return im
def mouse(lit):
    """A mouse, the button meant lit; 'wheel': with arrows."""
    m=Image.new('L',(S,S),0); ImageDraw.Draw(m).rounded_rectangle([17*K,3*K,83*K,97*K],33*K,fill=255)
    im=Image.new('RGBA',(S,S)); im.paste(RIM,(0,0),m); inner=erode(m,5)
    top=Image.new('L',(S,S),0); ImageDraw.Draw(top).rectangle([0,0,S,46*K],fill=255)
    im.paste(BODY,(0,0),inner)
    half=Image.new('L',(S,S),0); d=ImageDraw.Draw(half)
    if lit in ('left','right'): d.rectangle([0,0,50*K,46*K] if lit=='left' else [50*K,0,S,46*K],fill=255); im.paste(LIT,(0,0),ImageChops.darker(inner,half))
    d=ImageDraw.Draw(im); line=(154,163,179)
    if lit=='wheel':
        for a,y in ((1,12),(-1,76)): d.polygon([(50*K,(y if a>0 else y+12)*K),(36*K,(y+12 if a>0 else y)*K),(64*K,(y+12 if a>0 else y)*K)],fill=W)
        d.rounded_rectangle([40*K,29*K,60*K,71*K],10*K,fill=line); d.rounded_rectangle([43*K,32*K,57*K,68*K],7*K,fill=W)
        return im
    d.rectangle([18*K,44*K,82*K,48*K],fill=line); d.rectangle([48*K,5*K,52*K,46*K],fill=line)
    d.rounded_rectangle([41*K,14*K,59*K,39*K],9*K,fill=line); d.rounded_rectangle([44*K,17*K,56*K,36*K],6*K,fill=W if lit=='middle' else (38,43,52))
    return im
def small(kind):
    m=Image.new('L',(S,S),0); d=ImageDraw.Draw(m)
    if kind in('create','options'):
        d.rounded_rectangle([31*K,10*K,69*K,90*K],19*K,fill=255); im=body(m,5); d=ImageDraw.Draw(im)
        for i in range(3): d.rounded_rectangle([42*K,(33+13*i)*K,58*K,(39+13*i)*K],3*K,fill=W) if kind=='options' else d.rounded_rectangle([(41+7.5*i)*K,36*K,(44.5+7.5*i)*K,64*K],2*K,fill=W)
        return im
    im=body(disc(44),5); d=ImageDraw.Draw(im)
    if kind=='menu':
        for i in range(3): d.rounded_rectangle([29*K,(32+14*i)*K,71*K,(39+14*i)*K],3*K,fill=W)
    if kind=='view':
        d.rounded_rectangle([28*K,30*K,56*K,56*K],4*K,outline=W,width=int(6*K)); d.rounded_rectangle([43*K,44*K,73*K,71*K],4*K,fill=W)
    if kind in '+-':
        d.rounded_rectangle([26*K,45*K,74*K,55*K],3*K,fill=W)
        if kind=='+': d.rounded_rectangle([45*K,26*K,55*K,74*K],3*K,fill=W)
    return im

def ps(symbol, col): return face('', col, symbol)
XBOX = dict(a=face('A',(110,210,80)), b=face('B',(245,85,80)), x=face('X',(80,165,255)), y=face('Y',(255,205,50)))
PLAYSTATION = dict(a=ps('x',(126,146,240)), b=ps('o',(250,104,110)), x=ps('s',(246,157,200)), y=ps('t',(98,222,200)))
DUALSENSE = {k: face('', GREY, s, True) for k, s in zip('abxy', 'xost')}
def white(letters): return {k: face(c, W) for k, c in zip('abxy', letters)}
def make(faces, one, l1, r1, two, l2, r2, sticks, back, start, pad):
    out = dict(faces, lb=shoulder(one,l1,0), rb=shoulder(one,r1,1), lt=shoulder(two,l2,0), rt=shoulder(two,r2,1),
               ls=stick(sticks[0]), rs=stick(sticks[1]), back=small(back), start=small(start))
    out.update((n, dpad(n[0], pad)) for n in ('up','down','left','right'))
    out.update(stick_l=move('L','uldr'), stick_r=move('R','uldr'), stick_l_sides=move('L','lr'), stick_l_updown=move('L','ud'),
               stick_r_up=move('R','u'), stick_r_down=move('R','d'))
    return {k: v.resize((256,256), Image.LANCZOS) for k, v in out.items()}
PS = (('ps1','L1','R1','ps2','L2','R2'), ('L3','R3'), 'create', 'options', 'ps')
XB = ('xb1','LB','RB','xb2','LT','RT')
SETS = {
    'dualsense': make(DUALSENSE, *PS[0], *PS[1:-1], 'white'),
    'xbox': make(XBOX, *XB, ('LS','RS'), 'view', 'menu', 'xbox'),
    'steam': make(white('ABXY'), *PS[0], PS[1], 'view', 'menu', 'plain'),
    'switch': make(white('BAYX'), 'sw1','L','R','sw2','ZL','ZR', ('LS','RS'), '-', '+', 'plain'),
}
SETS['dualshock'] = make(PLAYSTATION, *PS[0], *PS[1:])
MOUSE = {f'mouse_{n}': mouse(n).resize((256,256), Image.LANCZOS) for n in ('left','right','middle','wheel')}

# The games' textures by the button they show (the default controls), and the
# settings menu's previews (manifest.txt).
GAMES = {
    'lcs': {'04b0fbf6eba64679': 'a', '78b5342568a073b0': 'y', 'bde2c5160e43d599': 'x', '063b3b49e8c2b6d2': 'up',
            '067bef7bfc2f3134': 'down', 'cdba748fbab26c67': 'left', '758800ad4315eba6': 'right',
            'b186c527e1c47076': 'lb', '256c2f68e5dceb63': 'rb'},
    'vcs': {'60a3a644467171e5': 'a', 'd0d9f396c36b7411': 'y', 'c075546801b74bf1': 'x', 'a1b7cc92002291c5': 'up',
            '47e8e408d74357d8': 'down', '784c33b4a3241b19': 'left', '3c60f292c5015937': 'right',
            '1c274bfc4808cd11': 'lb', '23ece69c64b71407': 'rb'},
}
PREVIEWS = {'cross': 'a', 'triangle': 'y', 'map_target': 'x', 'map_zoom_l': 'lb', 'map_zoom_r': 'rb',
            'dpad_up': 'up', 'dpad_down': 'down', 'dpad_left': 'left', 'dpad_right': 'right'}
def ps2_alpha(im): # the games' textures: 128 = opaque
    r, g, b, a = im.split(); return Image.merge('RGBA', (r, g, b, a.point(lambda v: (v*128+127)//255)))

root = pathlib.Path(__file__).resolve().parents[2] / 'games'
for game, keys in GAMES.items():
    for button, im in MOUSE.items():
        im.save(root / game / 'prompts' / 'keyboard' / f'button_{button}.png', optimize=True)
    for name, art in SETS.items():
        folder = root / game / 'prompts' / name
        for button, im in art.items():
            im.save(folder / f'button_{button}.png', optimize=True)
        for file in folder.glob('*-*.png'):
            if button := keys.get(file.name[:16]):
                ps2_alpha(art[button].resize((128,128), Image.LANCZOS)).save(file, optimize=True)
        for preview, button in PREVIEWS.items():
            art[button].resize((64,64), Image.LANCZOS).save(folder / f'preview_{preview}.png', optimize=True)

if len(sys.argv) > 1:
    N = 132; order = 'a b x y lb rb lt rt ls rs back start up left down right stick_l stick_r stick_l_sides stick_l_updown stick_r_up stick_r_down'.split()
    sheet = Image.new('RGB', (10+len(order)*(N+8), len(SETS)*(N+62)), (38,42,48))
    for r, art in enumerate(SETS.values()):
        for i, n in enumerate(order):
            for size, dx, dy in ((N,0,0), (46,43,N+6)):
                b = art[n].resize((size,size), Image.LANCZOS); sheet.paste(b, (10+i*(N+8)+dx, 8+r*(N+62)+dy), b)
    sheet.save(sys.argv[1])
