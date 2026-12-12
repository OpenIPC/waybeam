# Percent byte budget (shipped scheme) vs integer parity-per-frame (N),
# scaled for frames larger than the typical P frame.  Bursty Gilbert-Elliott
# loss over the datagram sequence (video then parity, per frame, in order).
import random, math
def frames(total_kbps, fps, share, slices=6, n=6000, gop=120, seed=1):
    rnd = random.Random(seed)
    video = total_kbps*(1-share)*1000/8/fps
    avg = video/slices; payload = min(3780, max(1400, int(avg*1.5)))
    out=[]
    for f in range(n):
        idr = f % gop == 0
        fb = video*(5 if idr else 1)*rnd.uniform(0.7,1.3)
        pk=[]
        for s in range(slices):
            sb = fb/slices*rnd.uniform(0.6,1.4)
            np_ = max(1, math.ceil(sb/payload)); pk += [int(sb/np_)]*np_
        out.append((idr,pk))
    return out
def blocks(pk):
    k=len(pk); nb=math.ceil(k/40); i=0
    for b in range(nb):
        kb=k//nb+(b<k%nb); yield pk[i:i+kb]; i+=kb
def r_percent(fr, pct):
    credit=0; res=[]
    for idr,pk in fr:
        rs=[]
        for blk in blocks(pk):
            plen=20+max(blk); credit+=sum(12+x for x in blk)*pct
            r=min(len(blk), credit//(100*plen)); credit-=r*100*plen; rs.append(r)
        res.append(rs)
    return res
def r_count(fr, N):
    kref=None; res=[]
    for idr,pk in fr:
        if not idr: kref = len(pk) if kref is None else kref*7/8+len(pk)/8
        kr = kref or 6
        res.append([min(len(b), max(N, round(N*len(b)/kr))) for b in blocks(pk)])
    return res
class GE:
    def __init__(s,pgb,pbg,lb,lg=0.0005,seed=7): s.r=random.Random(seed); s.b=False; s.pgb,s.pbg,s.lb,s.lg=pgb,pbg,lb,lg
    def lost(s):
        s.b = (s.r.random()>=s.pbg) if s.b else (s.r.random()<s.pgb)
        return s.r.random() < (s.lb if s.b else s.lg)
def run(fr, rs, ch):
    broken=0; brokidr=0; vb=0; pb=0
    for (idr,pk),rl in zip(fr,rs):
        ok=True
        for blk,r in zip(blocks(pk),rl):
            lost=sum(ch.lost() for _ in blk)+sum(ch.lost() for _ in range(r))
            vb+=sum(12+x for x in blk); pb+=r*(20+max(blk))
            if lost>r: ok=False
        if not ok: broken+=1; brokidr+=idr
    return broken/len(fr), pb/vb, brokidr
for fps in (60,120):
  for name,ch in (("random 1%",(0,1,0,0.01)),("bursty ~1% (bursts ~3)",(0.004,0.33,0.75,0.0005))):
    print(f"\n8000 kbps total, {fps} fps, 6 slices, IDR every 120 frames, loss {name}")
    print(f"  {'scheme':28} {'parity/video':>12} {'broken frames':>14} {'broken IDR':>10}")
    fr0=frames(8000,fps,0.2)
    for label,rs in [("no FEC",[[0]*len(list(blocks(p))) for _,p in fr0])]+\
        [(f"percent {p}% (now=25%)",r_percent(fr0,p)) for p in (15,25,40)]+\
        [(f"count N={n}",r_count(fr0,n)) for n in (1,2,3)]:
        b,ov,bi=run(fr0,rs,GE(*ch))
        print(f"  {label:28} {ov*100:11.1f}% {b*100:13.2f}% {bi:10d}")
