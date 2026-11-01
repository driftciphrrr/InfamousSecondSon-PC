# dump (hash -> id) from lang file records {u64 hash, u64 ptr, 0, 0}
import struct,sys,re
d=open(sys.argv[1],'rb').read(); base=0x208
out={}
for m in re.finditer(rb'u_[a-z0-9_]+\x00',d):
    t=m.start()-base
    b=struct.pack('<Q',t); i=d.find(b)
    if i>=8:
        h=struct.unpack_from('<Q',d,i-8)[0]; out[m.group()[:-1].decode()]=h
with open('langhash.txt','w') as f:
    for k,v in out.items(): f.write('%016x %s\n'%(v,k))
print(len(out))
