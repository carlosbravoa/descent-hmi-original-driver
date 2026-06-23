#!/usr/bin/env python3
# Convert a Descent HMIMIDIP .hmp to the sos3 HMIMIDIP013195 layout that
# sosMIDIInitSong (sos3) accepts: set the version date in the magic, and shift
# the track region from 0x308 to 0x388 (sos3 reads tracks at songData+0x388).
import sys,struct
if len(sys.argv)!=3:
    print("usage: hmp2hmi013195.py in.hmp out.hmp"); sys.exit(1)
d=bytearray(open(sys.argv[1],'rb').read())
assert d[:8]==b'HMIMIDIP', "not an HMIMIDIP file"
d[8:14]=b'013195'                                   # version date
out=bytearray(d[:0x308])+bytearray(0x80)+bytearray(d[0x308:])  # tracks 0x308->0x388
struct.pack_into('<I',out,0x20,struct.unpack_from('<I',out,0x20)[0]+0x80)  # size field
open(sys.argv[2],'wb').write(out)
print("wrote %s (%d bytes, tracks at 0x388)"%(sys.argv[2],len(out)))
