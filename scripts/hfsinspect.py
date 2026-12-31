#!/usr/bin/env python3
import struct,sys,plistlib
fn=sys.argv[1]
f=open(fn,'rb')
f.seek(1024); vh=f.read(512)
bs,total,free=struct.unpack_from('>III',vh,0x28)
cat_off=0x70+2*80
cat_size,clump,nblocks=struct.unpack_from('>QII',vh,cat_off)
exts=[]
for i in range(8):
 s,c=struct.unpack_from('>II',vh,cat_off+16+i*8)
 if c: exts.append((s,c))
# if catalog has more than 8 extents, overflow extents descriptor at 0x70+2*80+80
overflow=struct.unpack_from('>II',vh,cat_off+80)
if overflow[0] and overflow[1]:
 raise SystemExit('catalog overflow extents not handled: %r'% (overflow,))
lmap=[]
for s,c in exts:
 lmap.extend((s+b)*bs for b in range(c))
def rf(logical,size):
 out=bytearray()
 while size>0:
  b,off=divmod(logical,bs); n=min(size,bs-off)
  f.seek(lmap[b]+off); out+=f.read(n); logical+=n; size-=n
 return bytes(out)
hdr=rf(0,8192)
depth,root,leafrec,firstleaf,lastleaf,nsize,maxkey,totnodes,nfree=struct.unpack_from('>HIIIIHHII',hdr,14)
print(f'bs={bs} cat={cat_size} exts={exts} depth={depth} root={root} leafrec={leafrec} first={firstleaf} last={lastleaf} nsize={nsize} total={totnodes}')
def node(n):
 b=rf(n*nsize,nsize)
 fl,bl,kind,h,nrec,res=struct.unpack_from('>IIbBHH',b,0)
 roffs=[struct.unpack_from('>H',b,nsize-2-2*i)[0] for i in range(nrec)]
 return b,fl,bl,kind,h,nrec,roffs
def keyinfo(b,off):
 klen=struct.unpack_from('>H',b,off)[0]
 parent=struct.unpack_from('>I',b,off+2)[0]
 nl=struct.unpack_from('>H',b,off+6)[0]
 name=bytes(b[off+8:off+8+2*nl]).decode('utf-16-be','replace')
 return parent,name,off+2+klen
b,fl,bl,kind,h,nrec,roffs=node(root)
print('root node kind',kind,'h',h,'nrec',nrec,'offs',roffs[:3])
for off in roffs[:3]:
 p,nm,recoff=keyinfo(b,off)
 print(' rec',off,'parent',p,'name',nm,'recoff',recoff,'next',struct.unpack_from('>I',b,recoff)[0] if h>1 else '')
# dump all leaf entries into memory
entries={}
cur=firstleaf; leafcount=0
while cur:
 b,fl,bl,kind,h,nrec,roffs=node(cur); leafcount+=1
 if kind!=0xff and kind!=-1: print('unexpected kind',kind)
 for off in roffs:
  parent,name,recoff=keyinfo(b,off)
  rt=struct.unpack_from('>H',b,recoff)[0]
  if rt==1: # folder
   flags,valence,cnid=struct.unpack_from('>HII',b,recoff+2)
   entries.setdefault(parent,{})[name]=('d',cnid,flags,None)
  elif rt==2: # file
   flags,res,cnid=struct.unpack_from('>HII',b,recoff+2)
   # permissions offset: rec+2+2+2+4+4*4+4*4? Let's map
   # recordType 2 flags 2 reserved 4 cnid 4 create 4 content 4 attr 4 access 4 backup 4 perms (owner 4 group 4 admin 1 owner 1 mode 2 special 4)
   perm=recoff+2+2+4+4+4*5
   uid,gid,adm,of,mode,spec=struct.unpack_from('>IIBBHI',b,perm)
   # finder info 32 bytes after perms(16)
   fi=recoff+2+2+4+4+4*5+16
   df_off=fi+32+4+4
   logical,clump2,blocks=struct.unpack_from('>QII',b,df_off)
   ext=[]
   for i in range(8):
    s,c=struct.unpack_from('>II',b,df_off+16+i*8)
    if c: ext.append((s,c))
   # resource fork offset df_off+80
   entries.setdefault(parent,{})[name]=('f',cnid,flags,(uid,gid,mode,logical,blocks,ext,recoff,b))
  else:
   pass
 if fl==0: break
 cur=fl
print('leaves',leafcount,'dirs',len(entries))
def resolve(path):
 parts=[p for p in path.strip('/').split('/') if p]
 cnid=2; meta=None
 for p in parts:
  d=entries.get(cnid,{})
  if p not in d:
   raise KeyError(f'{p} under {cnid}; children: {list(d.keys())[:20]}')
  meta=d[p]; cnid=meta[1]
 return meta
if len(sys.argv)>2:
 for path in sys.argv[2:]:
  try:
   meta=resolve(path)
   print('\nPATH',path,'=>',meta[:3])
   if meta[0]=='f':
    uid,gid,mode,logical,blocks,ext,_,_=meta[3]
    print(f' uid={uid} gid={gid} mode={oct(mode)} size={logical} blocks={blocks} exts={ext}')
    data=rf(0,0)
    if logical<=4_000_000:
     # read data fork by extents
     out=bytearray(); rem=logical
     for s,c in ext:
      take=min(rem,c*bs); f.seek(s*bs); out+=f.read(take); rem-=take
     if not rem:
      if path.endswith('.plist'):
       try:
        obj=plistlib.loads(bytes(out)); print(' plist:',obj)
       except Exception as e:
        print(' not plist:',e,'head',bytes(out[:16]))
      else:
       print(' data:',bytes(out[:200]))
  except Exception as e:
   print('ERR',path,e)
