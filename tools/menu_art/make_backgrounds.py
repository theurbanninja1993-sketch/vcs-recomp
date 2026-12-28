import random, math
W,H=2560,1440
def pts(p): return ' '.join(f'{x:.1f},{y:.1f}' for x,y in p)
def poly(p,c,o=1): return f'<polygon points="{pts(p)}" fill="{c}" opacity="{o}"/>'
def ragged(rnd,a,b,n,amp):
    "points from a to b, torn like a dry brush"
    out=[]
    for i in range(n+1):
        t=i/n; x=a[0]+(b[0]-a[0])*t; y=a[1]+(b[1]-a[1])*t
        out.append((x+rnd.uniform(-amp,amp)*.5,y+rnd.uniform(-amp,amp)))
    return out
def brush(rnd,x,y,l,h,ang,c,o):
    up=[(x+l*i/24, y-h/2*math.sin(math.pi*min(1,(i+1)/6))*rnd.uniform(.55,1.1)) for i in range(25)]
    dn=[(x+l*i/24+rnd.uniform(-20,20), y+h/2*rnd.uniform(.5,1.1)) for i in range(24,-1,-1)]
    up[-1]=(x+l+rnd.uniform(0,90),y); return f'<g transform="rotate({ang} {x} {y})">'+poly(up+dn,c,o)+'</g>'
# ------------------------------------------------ Liberty City: night, bridge, skyline
def lcs():
    r=random.Random(7); s=[]
    s.append('<defs><linearGradient id="s" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#4b5560"/><stop offset=".55" stop-color="#39424c"/><stop offset="1" stop-color="#232a32"/></linearGradient></defs>')
    s.append(f'<rect width="{W}" height="{H}" fill="url(#s)"/>')
    for i in range(26): s.append(brush(r,r.uniform(-300,W-300),r.uniform(0,900),r.uniform(400,1300),r.uniform(20,90),-14,'#59646f',r.uniform(.12,.3)))
    # far skyline
    def sky(base,c,seed,hmin,hmax,wmin,wmax,x0=-20,x1=W+20,win=None):
        q=random.Random(seed); x=x0; p=[(x0,H)]; w_=[]
        while x<x1:
            w=q.uniform(wmin,wmax); h=q.uniform(hmin,hmax); y=base-h; k=q.random()
            p+= [(x,y+q.uniform(-5,5))]
            if k<.2: p+=[(x+w*.3,y),(x+w*.3,y-h*.13),(x+w*.45,y-h*.13),(x+w*.48,y-h*.36),(x+w*.52,y-h*.36),(x+w*.55,y-h*.13),(x+w*.7,y-h*.13),(x+w*.7,y)]
            elif k<.35: p+=[(x+w*.5,y-h*.16)]
            elif k<.5: p+=[(x+w*.2,y),(x+w*.2,y-26),(x+w*.42,y-26),(x+w*.42,y)]
            p+=[(x+w,y+q.uniform(-5,5))]
            if win:
                yy=y+30
                while yy<base-10:
                    xx=x+16
                    while xx<x+w-24:
                        if q.random()<.16: w_.append(f'<rect x="{xx:.0f}" y="{yy:.0f}" width="13" height="19" fill="{win}" opacity="{q.uniform(.35,.95):.2f}"/>')
                        xx+=26
                    yy+=40
            x+=w
        p.append((x1,H)); return poly(p,c)+''.join(w_)
    s.append(sky(1010,'#303943',3,150,430,60,150))
    # the bridge (a suspension bridge of our own: twin arched tower, deck to the right)
    b='#1f262e'; tx,ty=1010,250
    def tower(x,top,w,bot,arch=True):
        g=[]
        g.append(poly([(x-w*.62,top),(x+w*.62,top),(x+w*.62,top+34),(x+w*.55,top+34),(x+w*.55,top+70),(x+w*.5,top+70),(x+w*.54,bot),(x-w*.54,bot),(x-w*.5,top+70),(x-w*.55,top+70),(x-w*.55,top+34),(x-w*.62,top+34)],b))
        for cx in (x-w*.21,x+w*.21):
            a=w*.13; y0=top+w*.62; y1=(1200 if w>200 else 1100)-w*1.45
            for (u,v) in ((y0,y1),(y1+w*.32,bot)):
                g.append(f'<path d="M{cx-a:.0f} {v:.0f} V{u:.0f} Q{cx-a:.0f} {u-a*1.5:.0f} {cx:.0f} {u-a*2.3:.0f} Q{cx+a:.0f} {u-a*1.5:.0f} {cx+a:.0f} {u:.0f} V{v:.0f} Z" fill="#39424c"/>')
        return ''.join(g)
    def cable(x0,y0,x1,y1,sag,wd): return f'<path d="M{x0} {y0} Q{(x0+x1)/2} {max(y0,y1)+sag} {x1} {y1}" fill="none" stroke="{b}" stroke-width="{wd}"/>'
    def onq(x0,y0,x1,y1,sag,t):
        cx,cy=(x0+x1)/2,max(y0,y1)+sag; return ((1-t)**2*x0+2*t*(1-t)*cx+t*t*x1,(1-t)**2*y0+2*t*(1-t)*cy+t*t*y1)
    deck=lambda x: 1000-(x-tx)*.035-60*math.exp(-((x-tx)/900)**2)
    x2,y2=2330,470
    for c in ((tx,ty,x2,y2,470,11),(tx,ty+22,x2,y2+16,470,6),(-420,1100,tx,ty,-330,11),(x2,y2,3000,1000,-150,9)): s.append(cable(*c))
    for i in range(1,30):
        x,y=onq(tx,ty,x2,y2,470,i/30); s.append(f'<path d="M{x:.0f} {y:.0f} V{deck(x):.0f}" stroke="{b}" stroke-width="3.2"/>')
    for i in range(1,22):
        x,y=onq(-420,1100,tx,ty,-330,i/22)
        if y<deck(x): s.append(f'<path d="M{x:.0f} {y:.0f} V{deck(x):.0f}" stroke="{b}" stroke-width="3.2"/>')
    s.append(tower(tx,ty,250,1440)); s.append(tower(x2,y2,150,1440))
    top=[(x,deck(x)) for x in range(-20,W+41,60)]; s.append(poly(top+[(x,y+44) for x,y in reversed(top)],b))
    for x in range(-20,W,52): s.append(f'<path d="M{x} {deck(x)+40:.0f} L{x+26} {deck(x)+86:.0f} L{x+52} {deck(x+52)+40:.0f}" fill="none" stroke="{b}" stroke-width="8"/>')
    low=[(x,y+84) for x,y in top]; s.append(poly(low+[(x,y+14) for x,y in reversed(low)],b))
    for x in range(40,W,190): s.append(f'<path d="M{x} {deck(x):.0f} v-46 h20" fill="none" stroke="{b}" stroke-width="6"/><circle cx="{x+22}" cy="{deck(x)-42:.0f}" r="8" fill="#e8b45a"/>')
    # near roofs, black, with a few lit windows, a water tank and torn lower edge
    s.append(sky(1440,'#12171c',11,120,330,150,330,win='#d9a24a'))
    for x,y,k in ((420,1190,1),(1870,1150,1.25)):
        s.append(f'<g transform="translate({x} {y}) scale({k})"><path d="M-46 -40 L0 -82 L46 -40 V36 H-46 Z M-38 36 l-10 90 h10 l10 -90 Z M38 36 l10 90 h-10 l-10 -90 Z M-4 36 h8 v90 h-8 Z" fill="#12171c"/></g>')
    # red glow strokes low in the sky, the game's own colour
    g=[brush(r,r.uniform(-200,W-400),r.uniform(700,1000),r.uniform(500,1200),r.uniform(16,46),-3,'#a3242b',r.uniform(.10,.24)) for _ in range(12)]
    s[3:3]=g
    return s
# ------------------------------------------------ Vice City: sunset, sea, palms
def frond(rnd,x,y,ang,l,c,droop,o=1):
    "one palm leaf: a curved spine with leaflets on both sides"
    P=[]; a=ang; n=34; px,py=x,y; sp=[]
    for i in range(n+1):
        sp.append((px,py,a)); st=l/n; px+=math.cos(a)*st; py+=math.sin(a)*st; a+=droop/n*(1 if math.cos(ang)>=0 else -1)*(.5+i/n)
    out=[]
    for side in (1,-1):
        for i in range(2,n+1):
            t=i/n; x0,y0,a0=sp[i]; ll=l*.34*math.sin(math.pi*min(1,.14+t*.86))**.7*rnd.uniform(.75,1.1)
            aa=a0+side*(.95-.45*t)+rnd.uniform(-.09,.09); wd=l*.017
            nx,ny=-math.sin(a0),math.cos(a0); tx_,ty_=math.cos(a0),math.sin(a0)
            tipx=x0+math.cos(aa)*ll; tipy=y0+math.sin(aa)*ll+ll*.18
            out.append(f'M{x0-tx_*wd:.1f} {y0-ty_*wd:.1f}Q{x0+math.cos(aa)*ll*.5-tx_*wd:.1f} {y0+math.sin(aa)*ll*.5-ty_*wd:.1f} {tipx:.1f} {tipy:.1f}Q{x0+math.cos(aa)*ll*.5+tx_*wd:.1f} {y0+math.sin(aa)*ll*.5+ty_*wd:.1f} {x0+tx_*wd:.1f} {y0+ty_*wd:.1f}Z')
    d='M'+'L'.join(f'{a_:.1f} {b_:.1f}' for a_,b_,_ in sp)
    return f'<g opacity="{o}"><path d="{"".join(out)}" fill="{c}"/><path d="{d}" fill="none" stroke="{c}" stroke-width="{l*.016:.1f}" stroke-linecap="round"/></g>'
def palm(rnd,x,y,h,lean,c,size,n=11):
    s=[]; tx,ty=x+lean,y-h; w=size*.045
    s.append(f'<path d="M{x-w*1.5:.0f} {y} Q{x+lean*.2-w:.0f} {y-h*.55:.0f} {tx-w*.7:.0f} {ty:.0f} L{tx+w*.7:.0f} {ty:.0f} Q{x+lean*.2+w:.0f} {y-h*.55:.0f} {x+w*1.5:.0f} {y} Z" fill="{c}"/>')
    for i in range(n):
        a=-math.pi*1.12+math.pi*1.24*i/(n-1)+rnd.uniform(-.07,.07); s.append(frond(rnd,tx,ty,a,size*rnd.uniform(.82,1.05),c,1.5 if abs(math.cos(a))>.35 else .9))
    for i in range(4): s.append(f'<circle cx="{tx+rnd.uniform(-1,1)*w*1.2:.0f}" cy="{ty+rnd.uniform(.2,1.5)*w:.0f}" r="{w*.75:.0f}" fill="{c}"/>')
    return ''.join(s)
def vcs():
    r=random.Random(12); s=[]
    s.append('<defs><linearGradient id="s" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#b9a5e6"/><stop offset=".4" stop-color="#f3b3dc"/><stop offset=".74" stop-color="#ffd3bd"/><stop offset="1" stop-color="#ffe3bb"/></linearGradient><linearGradient id="w" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#8fd6e2"/><stop offset="1" stop-color="#58b7d1"/></linearGradient><linearGradient id="u" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#fff3c4"/><stop offset="1" stop-color="#ff9fb4"/></linearGradient><clipPath id="h"><rect width="2560" height="1010"/></clipPath></defs>')
    s.append(f'<rect width="{W}" height="{H}" fill="url(#s)"/>')
    for i in range(24): s.append(brush(r,r.uniform(-300,W-300),r.uniform(40,820),r.uniform(500,1400),r.uniform(14,64),-4,'#fff4f6',r.uniform(.14,.4)))
    # the sun in slats
    s.append('<g clip-path="url(#h)">'); cx,cy,R=1330,800,330
    s.append(f'<mask id="m"><rect width="{W}" height="{H}" fill="#fff"/>'+''.join(f'<rect x="0" y="{cy-40+i*52}" width="{W}" height="{6+i*5}" fill="#000"/>' for i in range(8))+'</mask>')
    s.append(f'<circle cx="{cx}" cy="{cy}" r="{R}" fill="url(#u)" mask="url(#m)"/></g>')
    # hotels along the beach, low and stepped
    x=-10; p=[(x,1012)]; q=random.Random(5)
    while x<W+20:
        w=q.uniform(70,190); h=q.uniform(26,120)
        if 1000<x<1650: h*=.35
        if q.random()<.4: p+=[(x,1012-h*.8),(x+w*.3,1012-h*.8),(x+w*.3,1012-h),(x+w*.45,1012-h),(x+w*.45,1012-h*1.35),(x+w*.55,1012-h*1.35),(x+w*.55,1012-h),(x+w*.7,1012-h),(x+w*.7,1012-h*.8),(x+w,1012-h*.8)]
        else: p+=[(x,1012-h),(x+w,1012-h)]
        x+=w
    p.append((W+20,1012)); s.append(poly(p,'#c58bcb'))
    s.append('<rect y="1010" width="2560" height="430" fill="url(#w)"/>')
    for i in range(60):
        y=1016+(i/60)**1.6*420; l=r.uniform(60,360)*(1+i/40); c='#fff2e0' if r.random()<.6 else '#ff9fc6'
        xx=(cx-l/2+r.uniform(-260,260)) if i%2 else r.uniform(-100,W); s.append(brush(r,xx,y,l,4+i*.22,0,c,r.uniform(.35,.8)))
    s.append(palm(r,300,1445,755,80,'#a95fb4',300)); s.append(palm(r,1960,1445,695,-60,'#a95fb4',270)); s.append(palm(r,2130,1445,825,50,'#a95fb4',290))
    # near palms and leaves in the corners
    s.append(palm(r,2440,1500,1010,-90,'#7a3f94',640,12))
    for a,l,x,y in ((-2.75,820,2640,1500),(-2.35,900,2700,1520),(-1.95,760,2640,1560),(-.45,760,-120,1520),(-.8,880,-140,1560),(-1.15,820,-60,1580)): s.append(frond(r,x,y,a,l,'#6a3488',.7))
    for a,l,x,y in ((.35,700,-120,-60),(.75,620,-90,-120),(1.1,560,60,-160)): s.append(frond(r,x,y,a,l,'#9a5aae',.5,.75))
    return s
for n,f in (('lcs',lcs),('vcs',vcs)):
    open(f'{n}.svg','w').write(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}">'+''.join(f())+'</svg>')
