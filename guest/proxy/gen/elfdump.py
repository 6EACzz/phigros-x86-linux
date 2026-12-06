#!/usr/bin/env python3
"""Minimal ELF64 reader: dump .dynsym (typed), and resolve OBJECT symbol payloads."""
import struct, sys

class Elf:
    def __init__(self, path):
        self.data = open(path,'rb').read()
        d = self.data
        assert d[:4] == b'\x7fELF' and d[4] == 2, 'not ELF64'
        self.e_shoff, = struct.unpack_from('<Q', d, 0x28)
        self.e_shentsize, self.e_shnum, self.e_shstrndx = struct.unpack_from('<HHH', d, 0x3a)
        self.e_phoff, = struct.unpack_from('<Q', d, 0x20)
        self.e_phentsize, self.e_phnum = struct.unpack_from('<HH', d, 0x36)
        self.secs = []
        for i in range(self.e_shnum):
            off = self.e_shoff + i*self.e_shentsize
            name, typ, flags, addr, offset, size, link, info, align, entsize = struct.unpack_from('<IIQQQQIIQQ', d, off)
            self.secs.append(dict(i=i,name_off=name,type=typ,flags=flags,addr=addr,offset=offset,size=size,link=link,info=info,entsize=entsize))
        shstr = self.secs[self.e_shstrndx]
        for s in self.secs:
            s['name'] = self.cstr(shstr['offset'] + s['name_off'])
        self.segs = []
        for i in range(self.e_phnum):
            off = self.e_phoff + i*self.e_phentsize
            p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack_from('<IIQQQQQQ', d, off)
            self.segs.append(dict(type=p_type,flags=p_flags,offset=p_offset,vaddr=p_vaddr,filesz=p_filesz,memsz=p_memsz))
    def cstr(self, off):
        end = self.data.index(b'\0', off)
        return self.data[off:end].decode('utf-8','replace')
    def vread(self, vaddr, n):
        for s in self.segs:
            if s['type'] == 1 and s['vaddr'] <= vaddr and vaddr+n <= s['vaddr']+s['filesz']:
                o = s['offset'] + (vaddr - s['vaddr'])
                return self.data[o:o+n]
        return None
    def dynsym(self):
        sec = next(s for s in self.secs if s['type'] == 11)  # SHT_DYNSYM
        strsec = self.secs[sec['link']]
        out = []
        n = sec['size'] // sec['entsize']
        for i in range(n):
            off = sec['offset'] + i*sec['entsize']
            st_name, st_info, st_other, st_shndx, st_value, st_size = struct.unpack_from('<IBBHQQ', self.data, off)
            if st_name == 0: continue
            out.append(dict(name=self.cstr(strsec['offset']+st_name), bind=st_info>>4, type=st_info&0xf,
                            vis=st_other&3, shndx=st_shndx, value=st_value, size=st_size))
        return out

STYPES = {0:'NOTYPE',1:'OBJECT',2:'FUNC',3:'SECTION',4:'FILE',5:'COMMON',6:'TLS',10:'IFUNC'}
BINDS = {0:'LOCAL',1:'GLOBAL',2:'WEAK',10:'UNIQUE'}

if __name__ == '__main__':
    e = Elf(sys.argv[1])
    mode = sys.argv[2] if len(sys.argv) > 2 else 'list'
    syms = e.dynsym()
    if mode == 'list':
        for s in sorted(syms, key=lambda s: s['name']):
            if s['shndx'] == 0: continue
            print('%s %s %s %d %#x %d' % (STYPES.get(s['type'],'?'), BINDS.get(s['bind'],'?'),
                  'DEF' if s['vis']==0 else 'HID%d'%s['vis'], s['shndx'], s['value'], s['size']))
