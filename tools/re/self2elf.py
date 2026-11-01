import struct,sys
d=open(sys.argv[1],'rb').read()
n=struct.unpack_from('<H',d,0x18)[0]
ents=[struct.unpack_from('<QQQQ',d,0x20+i*32) for i in range(n)]
eo=0x20+n*32
assert d[eo:eo+4]==b'\x7fELF',d[eo:eo+4]
e_type,=struct.unpack_from('<H',d,eo+16)
phoff,=struct.unpack_from('<Q',d,eo+0x20); phnum,=struct.unpack_from('<H',d,eo+0x38)
print('n',n,'e_type',hex(e_type),'phnum',phnum)
for e in ents: print('ent props %x idx %d off %x filesz %x memsz %x'%(e[0],(e[0]>>20)&0xfff,e[1],e[2],e[3]))
phs=[struct.unpack_from('<IIQQQQQQ',d,eo+phoff+i*56) for i in range(phnum)]
size=max([p[2]+p[5] for p in phs]+[eo+phoff+phnum*56-eo])
out=bytearray(size)
out[0:phoff+phnum*56]=d[eo:eo+phoff+phnum*56]
struct.pack_into('<H',out,16,2)  # ET_EXEC
for i,p in enumerate(phs):
    print('ph %d type %x flags %x off %x vaddr %x filesz %x memsz %x'%(i,p[0],p[1],p[2],p[3],p[5],p[6]))
    if p[5]==0: continue
    m=[e for e in ents if (e[0]>>20)&0xfff==i and e[0]&0x800]
    if not m: print('  no entry'); continue
    e=m[0]; out[p[2]:p[2]+p[5]]=d[e[1]:e[1]+p[5]]
    print('  from self off %x'%e[1])
open(sys.argv[2],'wb').write(out)
# keep only loadable segments for Ghidra
o=bytearray(open(sys.argv[2],'rb').read())
for i,p in enumerate(phs):
    t = 1 if i in (0,1,2) else 0
    struct.pack_into('<I',o,phoff+i*56,t)
struct.pack_into('<Q',o,0x28,0); struct.pack_into('<HHH',o,0x3a,0,0,0)
open(sys.argv[2],'wb').write(o)
