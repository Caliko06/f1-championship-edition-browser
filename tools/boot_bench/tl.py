import json,sys,collections
d=json.load(open(sys.argv[1])); t0=d['t0']; pic=d['pic']['wall'] if d['pic'] else 1e18
per=collections.OrderedDict()
for x in sorted(d['bodies'],key=lambda x:x['s']):
    k=x['p'].split('?')[0]; k=k.split('.brc/')[0]+('.brc' if '.brc/' in k else ''); k=k.replace('/PS3_GAME/USRDIR/','')
    if x['s']>pic: continue
    a=per.setdefault(k,[x['s'],x['e'],0,0]); a[0]=min(a[0],x['s']); a[1]=max(a[1],x['e']); a[2]+=x['n']; a[3]+=1
print('picture at %.1f s'%(pic-t0))
for k,(s,e,n,c) in sorted(per.items(),key=lambda kv:-kv[1][2])[:18]:
    print('%6.2f MB %3d req  %5.1f-%5.1f s  %s'%(n/1e6,c,s-t0,e-t0,k))
print('total %.1f MB'%(sum(v[2] for v in per.values())/1e6))
