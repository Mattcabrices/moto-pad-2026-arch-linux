#!/usr/bin/env python3
# Captures frames and checks that each one is complete and different, and that
# nothing is written to a buffer after it was returned. Set the formats first.
#   check-frames.py ORDER COUNT INPUT     e.g. check-frames.py 0,1,2,3 20 0
# ORDER = order of the buffers, INPUT = 0 rear, 1 front
import fcntl,mmap,struct,os,select,sys,array
order=[int(x) for x in sys.argv[1].split(',')]; cnt=int(sys.argv[2]); inp=int(sys.argv[3])
D=[x for x in os.listdir('/sys/class/video4linux') if open('/sys/class/video4linux/'+x+'/name').read()=='mtk-camsv\n'][0]
f=os.open('/dev/'+D,os.O_RDWR); io=lambda d,n,s:(d<<30)|(s<<16)|(ord('V')<<8)|n
def ctl(req,b): b=bytearray(b); fcntl.ioctl(f,req,b); return b
ctl(io(3,39,4),struct.pack('i',inp)); n=max(order)+1
ctl(io(3,8,20),struct.pack('IIIII',n,1,1,0,0)); B=[]
buf=lambda i:bytearray(struct.pack('III',i,1,0).ljust(60,b'\0')+struct.pack('I',1)).ljust(88,b'\0')
for i in range(n):
    b=ctl(io(3,9,88),buf(i)); off,=struct.unpack_from('I',b,64); ln,=struct.unpack_from('I',b,72); B.append(mmap.mmap(f,ln,offset=off))

P=b'\xa5'*4096
for i in range(n): B[i][:]=b'\xa5'*len(B[i])
def scan(d):
    r=[];st=None;pages=len(d)//4096
    for k in range(pages+1):
        c=k<pages and d[k*4096:k*4096+4096]!=P
        if c and st is None: st=k
        if not c and st is not None: r.append((st,k-1)); st=None
    return r[:5],sum(b-a+1 for a,b in r),pages

import time,hashlib
for i in order: ctl(io(3,15,88),buf(i))
ctl(io(1,18,4),struct.pack('i',1)); part=late=err=0; H=set(); Q=[]
for _ in range(cnt):
    if not select.select([f],[],[],2)[0]: print('TIMEOUT'); break
    b=ctl(io(3,17,88),buf(0)); i,=struct.unpack_from('I',b,0); fl,=struct.unpack_from('I',b,12); q,=struct.unpack_from('I',b,56); Q.append(q)
    d=B[i][:]; H.add(hashlib.md5(d).digest()); err+=bool(fl&0x40); r=scan(d); part+=r[1]!=r[2]
    B[i][:]=b'\xa5'*len(B[i]); time.sleep(.045); late+=scan(B[i])[1]!=0
    ctl(io(3,15,88),buf(i))
print('input',inp,'frames',len(Q),'different',len(H),'incomplete',part,'written after return',late,'error flag',err,'last seq',Q[-1])
