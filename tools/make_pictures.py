"""Make the example pictures used from step 54 on.

    python3 make_pictures.py OUTDIR

writes sunset.bmp (480 x 300, 24-bit), wallpaper.bmp (the same scene at
640 x 400) and badge.bmp (128 x 128, 32-bit with an alpha channel, using
BI_BITFIELDS and a version 4 info header). Everything is drawn with maths,
so the pictures are our own and free to use.
"""
import math, struct, sys
out = sys.argv[1]
def bmp24(path, w, h, px):
    row = (w*3+3)&~3; data=bytearray()
    for y in range(h-1,-1,-1):
        r=bytearray()
        for x in range(w):
            R,G,B = px(x,y); r += bytes((B,G,R))
        r += b'\0'*(row-w*3); data+=r
    hdr = struct.pack('<2sIHHI', b'BM', 54+len(data), 0, 0, 54)
    info = struct.pack('<IiiHHIIiiII', 40, w, h, 1, 24, 0, len(data), 2835, 2835, 0, 0)
    open(path,'wb').write(hdr+info+data)
def bmp32a(path, w, h, px):
    data=bytearray()
    for y in range(h-1,-1,-1):
        for x in range(w):
            R,G,B,A = px(x,y); data += bytes((B,G,R,A))
    info = struct.pack('<IiiHHIIiiII', 108, w, h, 1, 32, 3, len(data), 2835, 2835, 0, 0)
    info += struct.pack('<IIII', 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)
    info += b'sRGB'[::-1] + b'\0'*48       # colour space 'sRGB' + endpoints and gamma (unused)
    hdr = struct.pack('<2sIHHI', b'BM', 14+len(info)+len(data), 0, 0, 14+len(info))
    open(path,'wb').write(hdr+info+data)
def clamp(v): return max(0,min(255,int(v)))
def mix(a,b,t): return tuple(a[i]+(b[i]-a[i])*t for i in range(3))
K=float(sys.argv[2]) if len(sys.argv)>2 else 1.0
W,H=int(480*K),int(300*K); horizon=190*K; sunx,suny,sunr=300*K,165*K,34*K
def ridge(x,base,amp,f1,f2,ph): x=x/K; return K*base - K*amp*(0.6*math.sin(x*f1+ph)+0.4*math.sin(x*f2+ph*2.3))
def sunset(x,y):
    if y < horizon:
        t = y/horizon
        c = mix((20,24,72),(250,140,70),t**1.6)
        d = math.hypot(x-sunx,y-suny)
        if d < sunr: c = mix((255,236,170),(255,200,110),d/sunr)
        else: c = mix(c,(255,190,120), max(0,1-(d-sunr)/(90*K))*0.5)
        if y > ridge(x,165,22,0.021,0.047,0.5): c = (92,52,88)
        if y > ridge(x,182,14,0.035,0.08,1.7): c = (52,30,62)
        return tuple(clamp(v) for v in c)
    t=(y-horizon)/(H-horizon)
    c = mix((180,100,90),(30,24,60),t**0.7)
    if abs(x-sunx) < sunr*(1.2-t*0.6) and int(y/K*1.7)%5 < 2: c = mix(c,(255,210,140),0.7*(1-t))
    return tuple(clamp(v) for v in c)
bmp24(f'{out}/'+('wallpaper.bmp' if K!=1 else 'sunset.bmp'), W, H, sunset)
if K!=1: sys.exit()
S=128
def logo(x,y):
    cx=cy=S/2; d=math.hypot(x+0.5-cx,y+0.5-cy)
    R=56
    a = max(0,min(1,R-d+0.5))                  # soft edge
    sh = max(0,min(1,(R+6)-math.hypot(x+0.5-cx-4,y+0.5-cy-6)))*0.35   # shadow
    t=(y)/S
    c = mix((99,102,241),(236,72,153),t)
    ring = abs(d-36) < 5
    if ring: c = (255,255,255)
    if d < 14: c = (255,255,255)
    A = a + sh*(1-a)
    if A <= 0: return (0,0,0,0)
    col = tuple(v*a/A for v in c)              # shadow is black
    return (clamp(col[0]),clamp(col[1]),clamp(col[2]),clamp(A*255))
bmp32a(f'{out}/badge.bmp', S, S, logo)

if len(sys.argv) == 2:
    # No scale given: also make the wallpaper by running again at 4/3 size.
    import subprocess
    subprocess.run([sys.executable, __file__, out, '1.3333334'], check=True)
