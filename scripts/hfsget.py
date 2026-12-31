#!/usr/bin/env python3
import sys,struct,os
ARGS=sys.argv[:]
fn=ARGS[1]
# reuse hfsinspect definitions by importing pieces
src=open('/home/user/work/ios-s8/hfsinspect.py').read()
src=src.split("if len(sys.argv)>2:")[0]
# prevent its argv path usage: it uses sys.argv[1] only
sys.argv=[sys.argv[0],fn]
import io,contextlib
with contextlib.redirect_stdout(io.StringIO()):
 exec(src)
def resolve(path):
 cid=2; meta=None
 for p in [x for x in path.strip('/').split('/') if x]:
  d=entries.get(cid,{})
  if p not in d: raise KeyError(f'{p} under {cid}; first={list(d.keys())[:8]}')
  meta=d[p]; cid=meta[1]
 return meta
def readfile(m):
 uid,gid,mode,logical,blocks,ext,_,_=m[3]
 out=bytearray(); rem=logical
 # Extents list handles first 8; for contiguous larger files may need overflow extents not stored. Most files small/contiguous.
 for s,c in ext:
  if rem<=0: break
  take=min(rem,c*bs); f.seek(s*bs); out+=f.read(take); rem-=take
 if rem>0:
  raise RuntimeError(f'file has {rem} bytes beyond 8 extents; overflow extents unsupported')
 return bytes(out)
cmd=ARGS[2]
if cmd=='cat':
 m=resolve(ARGS[3]); data=readfile(m); sys.stdout.buffer.write(data)
elif cmd=='info':
 m=resolve(ARGS[3]); print(m[:3]);
 if m[0]=='f': print('uid',m[3][0],'gid',m[3][1],'mode',oct(m[3][2]),'size',m[3][3],'blocks',m[3][4],'ext',m[3][5])
elif cmd=='ls':
 p=ARGS[3]; m=resolve(p); cid=m[1]
 for n,x in sorted(entries.get(cid,{}).items()): print(('d' if x[0]=='d' else 'f'),x[1],n, (x[3][3] if x[0]=='f' else ''))
elif cmd=='find':
 pat=ARGS[3].lower()
 def pathof(cid):
  # cache parent pointers
  pass
 par={}
 for p,d in entries.items():
  for n,m in d.items(): par[m[1]]=(p,n)
 def pth(cid):
  parts=[]
  while cid in par and cid!=2:
   p,n=par[cid]; parts.append(n); cid=p
  return '/'+'/'.join(reversed(parts))
 for p,d in entries.items():
  for n,x in d.items():
   if pat in n.lower() or pat in pth(x[1]).lower(): print(pth(x[1]),x[0],x[1], x[3][3] if x[0]=='f' else '')
