import re,sys
src,dst=sys.argv[1],sys.argv[2]
ib=open(src+'/Opd2515InputBridge.cpp').read()
# hardware access -> simulator hooks (only change to the driver code)
def cut(s,start,new):
    i=s.index(start); j=s.index('\n}\n',i)+3; return s[:i]+new+s[j:]
ib=cut(ib,'__attribute__((noinline))\nuint32_t mmioRd32','}\nuint32_t sim_rd(uint64_t);\nnamespace {\nuint32_t mmioRd32(volatile uint8_t*b,uint64_t o){return sim_rd((uint64_t)o);}\n')
ib=cut(ib,'__attribute__((noinline))\nvoid mmioWr32','void mmioWr32(volatile uint8_t*,uint64_t,uint32_t){}\n')
ib=cut(ib,'bool spmiObsRead8(','}\nbool sim_key(uint32_t apid,uint8_t&out);\nnamespace {\nbool spmiObsRead8(volatile uint8_t*,uint32_t apid,uint8_t,uint8_t&out){return sim_key(apid,out);}\n')
# APID table walk -> fixed ids
i=ib.index('    const uint32_t ver = mmioRd32'); j=ib.index('    ownerMap->release();\n    coreMap->release();')
ib=ib[:i]+'    int ponApid=1, volDnApid=2; uint32_t volDnMap=0, ver=0,maxApids=0; bool v8=true; (void)owner;(void)core;(void)cmap;\n'+ib[j:]
ib=ib.replace('__asm__ volatile("dmb ish" ::: "memory");','')
open(dst+'/ib.cpp','w').write(ib)
bl=open(src+'/Opd2515Backlight27.cpp').read()
i=bl.index('Opd2515Backlight27::MetaClass Opd2515Backlight27::gMetaClass;'); j=bl.index('extern "C" void opd2515_backlight_publish')
bl=bl[:i]+bl[j:]
bl=bl.replace('    OSDeclareDefaultStructors(Opd2515Backlight27)\n','')
bl+='\nIOReturn sim_cb(OSDictionary*d){return gService?gService->setProperties(d):0;}\n'
open(dst+'/bl.cpp','w').write(bl)
