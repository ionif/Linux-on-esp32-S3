import sys, numpy as np
from PIL import Image, ImageDraw, ImageFilter
S=sys.argv[1]; frames=sys.argv[2:]
B8=np.array([[0,32,8,40,2,34,10,42],[48,16,56,24,50,18,58,26],[12,44,4,36,14,46,6,38],[60,28,52,20,62,30,54,22],
 [3,35,11,43,1,33,9,41],[51,19,59,27,49,17,57,25],[15,47,7,39,13,45,5,37],[63,31,55,23,61,29,53,21]])
def load(f):
    d=open(f,'rb').read(); idx=np.frombuffer(d[:64000],np.uint8).reshape(200,320)
    pal=np.frombuffer(d[64000:64768],np.uint8).reshape(256,3).astype(float)
    y=(0.299*pal[:,0]+0.587*pal[:,1]+0.114*pal[:,2])/255.0
    return y[idx]
def nearest(y): # current: x*2/3
    xs=(np.arange(480)*2)//3; ys=(np.arange(300)*2)//3; return y[np.ix_(ys,xs)]
def smooth(y): return np.asarray(Image.fromarray((y*255).astype(np.uint8)).resize((480,300),Image.BILINEAR),float)/255
def levels(y,lo=2,hi=98):
    a,b=np.percentile(y,[lo,hi]); return np.clip((y-a)/max(b-a,1e-3),0,1)
def sharpen(y,amt=1.0):
    im=Image.fromarray((y*255).astype(np.uint8)); bl=np.asarray(im.filter(ImageFilter.GaussianBlur(1.2)),float)/255
    return np.clip(y+amt*(y-bl),0,1)
def bayer(y):
    t=(B8[np.arange(y.shape[0])[:,None]%8,np.arange(y.shape[1])[None,:]%8]+0.5)/64; return y>=t
def errdiff(y,kind):
    y=y.copy(); h,w=y.shape; out=np.zeros_like(y,bool)
    for r in range(h):
        for c in range(w):
            o=y[r,c]; n=1.0 if o>=0.5 else 0.0; out[r,c]=n>0; e=o-n
            if kind=='fs':
                for dr,dc,k in ((0,1,7/16),(1,-1,3/16),(1,0,5/16),(1,1,1/16)):
                    rr,cc=r+dr,c+dc
                    if rr<h and 0<=cc<w: y[rr,cc]+=e*k
            else: # atkinson
                for dr,dc in ((0,1),(0,2),(1,-1),(1,0),(1,1),(2,0)):
                    rr,cc=r+dr,c+dc
                    if rr<h and 0<=cc<w: y[rr,cc]+=e/8
    return out
methods=[
 ('1 now: nearest, gamma .55, Bayer', lambda y: bayer(nearest(y)**0.55)),
 ('2 nearest, gamma 1.0, Bayer', lambda y: bayer(nearest(y))),
 ('3 smooth+levels, gamma .8, Bayer', lambda y: bayer(levels(smooth(y))**0.8)),
 ('4 smooth+levels+sharpen, Bayer', lambda y: bayer(sharpen(levels(smooth(y))**0.8))),
 ('5 smooth+levels, gamma .8, Floyd-Steinberg', lambda y: errdiff(levels(smooth(y))**0.8,'fs')),
 ('6 smooth+levels+sharpen, Atkinson', lambda y: errdiff(sharpen(levels(smooth(y))**0.8),'atk')),
]
cols=len(frames); W,H=480,300; pad=26
sheet=Image.new('L',(cols*(W+10)+10,len(methods)*(H+pad)+10),200); dr=ImageDraw.Draw(sheet)
ys=[load(f) for f in frames]
for mi,(name,fn) in enumerate(methods):
    for ci,y in enumerate(ys):
        img=Image.fromarray(np.where(fn(y),255,0).astype(np.uint8))
        x0=10+ci*(W+10); y0=10+mi*(H+pad)+pad-6
        sheet.paste(img,(x0,y0))
    dr.text((10,10+mi*(H+pad)),name,fill=0)
sheet.save(S+'/dither-compare.png'); print('ok',sheet.size)
