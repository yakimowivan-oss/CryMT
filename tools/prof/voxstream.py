"""The voxel stream of gi_flicker.ps1 -Stream 2 (CRYMT_GISTREAM=2): per record the camera's and the grids' moves, the z-prepass
draws and skipped replays, and per level the opacity's sum over time (32^3 mip-2 blocks) with its biggest steps.
voxstream.py <dir with voxstream.raw>"""
import sys, numpy as np
d=sys.argv[1]
H=4+8+12+48+16; n=32; S=H+4*n**3
raw=np.memmap(d+'/voxstream.raw',dtype=np.uint8,mode='r')
N=len(raw)//S
R=raw[:N*S].reshape(N,S)
fr=R[:,:4].copy().view(np.uint32).ravel(); t=R[:,4:12].copy().view(np.float64).ravel()
cam=R[:,12:24].copy().view(np.float32).reshape(N,3); grid=R[:,24:72].copy().view(np.int32).reshape(N,4,3)
tail=R[:,72:88].copy().view(np.uint32).reshape(N,4)
cuts=[0]+[i for i in range(1,N) if t[i]-t[i-1]>0.7]+[N]
for a,b in zip(cuts[:-1],cuts[1:]):
    if b-a<100: continue
    print('record %d frames, %.1f fps'%(b-a,(b-a-1)/(t[b-1]-t[a])))
    c=cam[a:b]; print(' cam range',c.max(0)-c.min(0),'grid changes per level',[int((np.abs(np.diff(grid[a:b,l],axis=0)).sum(1)>0).sum()) for l in range(4)])
    print(' z draws min/median/max',tail[a:b,0].min(),np.median(tail[a:b,0]),tail[a:b,0].max(),' skipped per frame mean',np.diff(tail[a:b,1].astype(np.int64)).mean(),'max',np.diff(tail[a:b,1].astype(np.int64)).max())
    V=R[a:b,H:].reshape(b-a,4,n**3)
    for l in range(4):
        X=V[:,l].astype(np.float32)/255
        s=X.sum(1); ds=np.diff(s)
        up=np.abs(np.diff(X,axis=0)).sum(1)
        print(' level %d: opacity sum mean %.1f std %.2f; biggest steps'%(l,s.mean(),s.std()),' '.join('%d:%+.1f(abs %.1f)'%(i+1,ds[i],up[i]) for i in np.argsort(-np.abs(ds))[:8]))
print('--- skips vs steps')
for a,b in zip(cuts[:-1],cuts[1:]):
    if b-a<100: continue
    sk=np.diff(tail[a:b,1].astype(np.int64),prepend=int(tail[a,1]))
    V=R[a:b,H:].reshape(b-a,4,n**3)
    big=np.where(sk>300)[0]
    print('frames with >300 skipped: %d of %d'%(len(big),b-a), big[:80].tolist())
    print('   any skipped: %d'%((sk>0).sum()), 'dist', np.percentile(sk,[50,75,90,95,99]))
    s=V[:,0].astype(np.float32).sum(1)/255
    d0=np.diff(s,prepend=s[0])
    # mean change by frames since the last big skip
    last=-1; by={}
    for i in range(len(s)):
        if sk[i]>300: last=i
        if last>=0: by.setdefault(i-last,[]).append(d0[i])
    print('   level 0 mean step by frames since a big skip:',' '.join('%d:%.0f(%d)'%(k,np.mean(v),len(v)) for k,v in sorted(by.items())[:16]))
    ups=np.argsort(-d0)[:12]
    print('   biggest ups at',sorted(ups.tolist()),'their giFrame mod 3', [int(tail[a+i,2])%3 for i in sorted(ups)])
