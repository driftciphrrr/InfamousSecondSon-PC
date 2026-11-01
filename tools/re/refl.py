import struct,re,collections
d=open('eboot.elf','rb').read()
OFF=0x4000
def q(va): return struct.unpack_from('<Q',d,va+OFF)[0]
def cstr(va):
    if not (0xa00000<=va<0xcc8000+0xd8000): return None
    s=d[va+OFF:va+OFF+96]; z=s.find(b'\0')
    if z<=0: return None
    try: t=s[:z].decode('ascii')
    except: return None
    return t if re.fullmatch(r'[A-Za-z_][A-Za-z0-9_:<>, ]*',t) else None
lo,hi=0xcc8000,0xcc8000+0xd6f08
# field entries: name ptr at +0x38, hash at +0x48
ents={}
for va in range(lo,hi-0x60,8):
    n=cstr(q(va+0x38))
    if n and n.isupper() is not None and q(va+0x48)>0xffffffff:
        ents[va]=n
print('entries',len(ents))
# runs with stride 0x60
runs=[];seen=set()
for va in sorted(ents):
    if va in seen: continue
    r=[va]
    while r[-1]+0x60 in ents: r.append(r[-1]+0x60)
    for x in r: seen.add(x)
    runs.append(r)
print('runs',len(runs))
# pointers to run starts
ptrs=collections.defaultdict(list)
starts={r[0]:r for r in runs}
for va in range(lo,hi,8):
    v=q(va)
    if v in starts: ptrs[v].append(va)
out=open('refl.txt','w')
for r in runs:
    owners=ptrs.get(r[0],[])
    # guess class name near owner
    cname='?'
    for o in owners:
        for k in range(-0x40,0x40,8):
            s=cstr(q(o+k))
            if s and (s.startswith('C') or s.startswith('S')) and not s.isupper(): cname=s;break
    out.write('RUN %x n=%d owners=%s class=%s\n'%(r[0],len(r),[hex(o) for o in owners],cname))
    for va in r:
        out.write('   off=%-6x type=%-10x fn=%-8x %s\n'%(q(va-0x38+0x38-0x38) if False else q(va), q(va+0x50), q(va+0x58), ents[va]))
out.close()
