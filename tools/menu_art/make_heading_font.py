# The menu's heading font "Stories Block": every letter is cells of a coarse grid, traced and with rounded corners.
import sys, math
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.pens.cu2quPen import Cu2QuPen
CW=[95,95,62,95,95,62,95,95]; RH=[165,108,155,108,165]
G={
'a':'11111/00011/11111/11011/11111','b':'11000/11000/11111/11011/11111','c':'11111/11011/11000/11011/11111',
'd':'00011/00011/11111/11011/11111','e':'11111/11011/11111/11000/11111','f':'11111/11000/11110/11000/11000',
'g':'11111/11011/11111/00011/11111','h':'11000/11000/11111/11011/11011','i':'11/00/11/11/11',
'j':'00011/00000/00011/11011/11111','k':'11011/11011/11110/11011/11011','l':'11000/11000/11000/11000/11110',
'm':'11111111/11011011/11011011/11011011/11011011','n':'11111/11011/11011/11011/11011','o':'11111/11011/11011/11011/11111',
'p':'11111/11011/11111/11000/11000','q':'11111/11011/11111/00011/00011','r':'11111/11011/11000/11000/11000',
's':'11111/11000/11111/00011/11111','t':'11111/01110/01110/01110/01110','u':'11011/11011/11011/11011/11111',
'v':'11011/11011/11011/11111/01110','w':'11011011/11011011/11011011/11011011/11111111','x':'11011/11011/01110/11011/11011',
'y':'11011/11011/11111/00011/11111','z':'11111/00011/01110/11000/11111',
'0':'11111/11011/11011/11011/11111','1':'11110/01110/01110/01110/01110','2':'11111/00011/11111/11000/11111',
'3':'11111/00011/01111/00011/11111','4':'11011/11011/11111/00011/00011','5':'11111/11000/11111/00011/11111',
'6':'11111/11000/11111/11011/11111','7':'11111/00011/00011/00011/00011','8':'11111/11011/11111/11011/11111','9':'11111/11011/11111/00011/11111',
'.':'00/00/00/00/11',':':'00/11/00/11/00','!':'11/11/11/00/11','-':'0000/0000/1111/0000/0000','/':'00011/00110/01110/01100/11000',
'?':'11111/00011/01111/00000/01100','&':'11110/11000/11111/11011/11111','+':'00000/01110/11111/01110/00000',
}
def trace(rows):
    n=max(map(len,rows)); f=lambda x,y: 0<=y<5 and 0<=x<n and rows[y][x]=='1'
    edges={}
    for y in range(5):
        for x in range(n):
            if not f(x,y): continue
            # clockwise in y-down grid
            if not f(x,y-1): edges.setdefault((x,y),[]).append((x+1,y))
            if not f(x+1,y): edges.setdefault((x+1,y),[]).append((x+1,y+1))
            if not f(x,y+1): edges.setdefault((x+1,y+1),[]).append((x,y+1))
            if not f(x-1,y): edges.setdefault((x,y+1),[]).append((x,y))
    loops=[]
    while edges:
        s=next(iter(edges)); p=s; loop=[]; d=None
        while True:
            opts=edges[p]
            q=opts[0]
            if len(opts)>1 and d: # turn right at a corner where two cells touch
                q=max(opts,key=lambda o:d[0]*(o[1]-p[1])-d[1]*(o[0]-p[0]))
            opts.remove(q)
            if not opts: del edges[p]
            d=(q[0]-p[0],q[1]-p[1]); loop.append(p); p=q
            if p==s: break
        # drop points on straight lines
        out=[]
        for i,c in enumerate(loop):
            a=loop[i-1]; b=loop[(i+1)%len(loop)]
            if (c[0]-a[0])*(b[1]-c[1])!=(c[1]-a[1])*(b[0]-c[0]): out.append(c)
        loops.append(out)
    return loops
X=[0]
for w in CW: X.append(X[-1]+w)
top=sum(RH); Y=[top]
for h in RH: Y.append(Y[-1]-h)
def glyph(rows):
    tp=TTGlyphPen(None); pen=Cu2QuPen(tp,1.0)
    for lp in trace(rows):
        P=[(X[x],Y[y]) for x,y in lp]; n=len(P); segs=[]
        for i in range(n):
            a,c,b=P[i-1],P[i],P[(i+1)%n]
            la=math.dist(a,c); lb=math.dist(c,b)
            cross=(c[0]-a[0])*(b[1]-c[1])-(c[1]-a[1])*(b[0]-c[0])
            r=min(46 if cross<0 else 16, la/2, lb/2)
            p1=(c[0]+(a[0]-c[0])*r/la,c[1]+(a[1]-c[1])*r/la); p2=(c[0]+(b[0]-c[0])*r/lb,c[1]+(b[1]-c[1])*r/lb)
            segs.append((p1,c,p2))
        pen.moveTo(segs[0][0])
        for i,(p1,c,p2) in enumerate(segs):
            if i: pen.lineTo(p1)
            k=.55; pen.curveTo((p1[0]+(c[0]-p1[0])*k,p1[1]+(c[1]-p1[1])*k),(p2[0]+(c[0]-p2[0])*k,p2[1]+(c[1]-p2[1])*k),p2)
        pen.closePath()
    return tp.glyph()
gl={'.notdef':glyph(['11111']*5),'space':TTGlyphPen(None).glyph()}; adv={'.notdef':(490,0),'space':(230,0)}; cmap={32:'space'}
for ch,s in G.items():
    rows=s.split('/'); nm='u%04X'%ord(ch); gl[nm]=glyph(rows); cmap[ord(ch)]=nm
    if ch.isalpha(): cmap[ord(ch.upper())]=nm
    adv[nm]=(max(X[len(r.rstrip('0'))] for r in rows)+44,0)
fb=FontBuilder(1000,isTTF=True); fb.setupGlyphOrder(list(gl)); fb.setupCharacterMap(cmap); fb.setupGlyf(gl)
fb.setupHorizontalMetrics({k:(a,gl[k].xMin if hasattr(gl[k],'xMin') else 0) for k,(a,_) in adv.items()})
fb.setupHorizontalHeader(ascent=850,descent=-150)
fb.setupNameTable({'familyName':'Stories Block','styleName':'Regular','copyright':'Made for this port; same licence as the port (GPL-3.0)'})
fb.setupOS2(sTypoAscender=850,sTypoDescender=-150,usWinAscent=850,usWinDescent=150); fb.setupPost(); fb.save('stories_block.ttf')
