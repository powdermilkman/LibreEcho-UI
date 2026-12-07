"""A fake BLE peripheral for esphomed's --ble-gatt-socket test transport.

esphomed connects an AF_UNIX SOCK_SEQPACKET socket per BLE connection and
sends a 7-byte hello (address least significant byte first, then the ESPHome
address type); every later packet is one ATT PDU.  This server answers as a
small GATT database would, with an ATT_MTU of 100 so long reads and writes
take several PDUs.
"""
import os,socket,struct,threading

PRIMARY,CHARACTERISTIC=0x2800,0x2803
CUSTOM_SERVICE=bytes.fromhex('f0debc9a785634127856341278563412')   # 12345678-1234-5678-1234-56789abcdef0, ATT order
CUSTOM_CHAR=bytes.fromhex('f1debc9a785634127856341278563412')      # ...def1

def u16(v):return struct.pack('<H',v)

class Database:
 def __init__(self):
  # handle: (type uuid bytes, value bytes)
  a={}
  a[1]=(u16(PRIMARY),u16(0x1800))
  a[2]=(u16(CHARACTERISTIC),bytes([0x02])+u16(3)+u16(0x2a00))
  a[3]=(u16(0x2a00),b'Fixture')
  a[6]=(u16(PRIMARY),u16(0x180f))
  a[7]=(u16(CHARACTERISTIC),bytes([0x12])+u16(8)+u16(0x2a19))
  a[8]=(u16(0x2a19),bytes([87]))
  a[9]=(u16(0x2902),b'\0\0')
  a[10]=(u16(PRIMARY),CUSTOM_SERVICE)
  a[11]=(u16(CHARACTERISTIC),bytes([0x0e])+u16(12)+CUSTOM_CHAR)
  a[12]=(CUSTOM_CHAR,bytes(range(256))+bytes(range(44)))
  a[13]=(u16(0x2901),b'Long')
  self.a=a;self.ends={1:5,6:9,10:0xffff}

class Peripheral:
 MTU=100
 def __init__(self,path):
  self.path=path;self.db=Database();self.hellos=[];self.writes=[];self.commands=[];self.client_mtu=None;self.pdus=[];self.conn=None
  self.s=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET);self.s.bind(path);self.s.listen(4);self.running=True
  self.t=threading.Thread(target=self.serve,daemon=True);self.t.start()
 def close(self):
  self.running=False
  try:self.s.shutdown(socket.SHUT_RDWR)
  except OSError:pass
  self.s.close()
  if self.conn:
   try:self.conn.close()
   except OSError:pass
 def disconnect(self):
  """The device drops the link."""
  if self.conn:self.conn.shutdown(socket.SHUT_RDWR);self.conn.close();self.conn=None
 def serve(self):
  while self.running:
   try:c,_=self.s.accept()
   except OSError:return
   threading.Thread(target=self.session,args=(c,),daemon=True).start()
 def session(self,c):
  self.conn=c;mtu=23
  try:
   hello=c.recv(16);self.hellos.append(hello)
   while True:
    p=c.recv(1024)
    if not p:return
    self.pdus.append(p);out=self.answer(p,mtu)
    if p[0]==0x02:mtu=min(self.MTU,struct.unpack_from('<H',p,1)[0])
    for o in out:c.send(o)
  except OSError:return
 def error(self,op,handle,code):return [bytes([0x01,op])+u16(handle)+bytes([code])]
 def answer(self,p,mtu):
  op=p[0];a=self.db.a
  if op==0x02:
   self.client_mtu=struct.unpack_from('<H',p,1)[0];return [bytes([0x03])+u16(self.MTU)]
  if op==0x10:
   start,end=struct.unpack_from('<HH',p,1);out=b'';size=None
   for h in sorted(a):
    if start<=h<=end and a[h][0]==u16(PRIMARY):
     entry=u16(h)+u16(self.db.ends[h])+a[h][1]
     if size is None:size=len(entry)
     if len(entry)!=size or 2+len(out)+size>mtu:break
     out+=entry
   return [bytes([0x11,size])+out] if out else self.error(op,start,0x0a)
  if op==0x08:
   start,end,kind=struct.unpack_from('<HHH',p,1);out=b'';size=None
   for h in sorted(a):
    if start<=h<=end and a[h][0]==u16(kind):
     entry=u16(h)+a[h][1]
     if size is None:size=len(entry)
     if len(entry)!=size or 2+len(out)+size>mtu:break
     out+=entry
   return [bytes([0x09,size])+out] if out else self.error(op,start,0x0a)
  if op==0x04:
   start,end=struct.unpack_from('<HH',p,1);out=b'';fmt=None
   for h in sorted(a):
    if start<=h<=end:
     t=a[h][0];f=1 if len(t)==2 else 2
     if fmt is None:fmt=f
     if f!=fmt or 2+len(out)+2+len(t)>mtu:break
     out+=u16(h)+t
   return [bytes([0x05,fmt])+out] if out else self.error(op,start,0x0a)
  if op in (0x0a,0x0c):
   h=struct.unpack_from('<H',p,1)[0];off=struct.unpack_from('<H',p,3)[0] if op==0x0c else 0
   if h not in a:return self.error(op,h,0x01)
   v=a[h][1]
   if op==0x0c and off>len(v):return self.error(op,h,0x07)
   return [bytes([op+1])+v[off:off+mtu-1]]
  if op in (0x12,0x52):
   h=struct.unpack_from('<H',p,1)[0];v=p[3:]
   if op==0x52:self.commands.append((h,v));return []
   self.writes.append((h,v))
   if h not in a:return self.error(op,h,0x01)
   a[h]=(a[h][0],v)
   out=[bytes([0x13])]
   if h==9 and v==b'\x01\x00':out.append(bytes([0x1b])+u16(8)+bytes([42]))
   if h==9 and v==b'\x02\x00':out.append(bytes([0x1d])+u16(8)+bytes([43]))
   return out
  if op==0x16:
   h,off=struct.unpack_from('<HH',p,1);self.prepared=getattr(self,'prepared',[]);self.prepared.append((h,off,p[5:]));return [bytes([0x17])+p[1:]]
  if op==0x18:
   done=bytearray();handle=None
   for h,off,v in getattr(self,'prepared',[]):handle=h;done[off:off+len(v)]=v
   if handle is not None and p[1]==1:a[handle]=(a[handle][0],bytes(done))
   self.writes.append(('execute',handle,bytes(done)));self.prepared=[];return [bytes([0x19])]
  if op==0x1e:return []
  return self.error(op,0,0x06)
