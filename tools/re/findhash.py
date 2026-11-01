import struct,sys
files=sys.argv[2:]
data=[(f,open(f,'rb').read()) for f in files]
for line in open('langhash.txt'):
    h,name=line.split()
    if not any(k in name for k in sys.argv[1].split(',')): continue
    b=struct.pack('<Q',int(h,16))
    res=[]
    for f,d in data:
        c=d.count(b)
        if c: res.append('%s:%d@%x'%(f.split('/')[-1],c,d.find(b)))
    print(name, ' '.join(res))
