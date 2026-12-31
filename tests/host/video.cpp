// SPDX-License-Identifier: BSD-2-Clause-Patent
// Parameter negotiation only. No hardware decode or RGB conversion here.
#include <cassert>
#include <cstdlib>
#include <cstdio>
#include "qcom_iris/kernel/VtWire.h"
#include "qcom_iris/include/QcomIrisColor.h"
using namespace vtwire;
struct Session {
    bool tenBit, colorChanged;
    uint32_t colorSpace, temporalLayers, parameterSetsSize, parameterSetsCapacity, nalLength;
    uint8_t colorYcbcr, colorXfer, colorQuant;
    uint8_t *parameterSets;
};
constexpr unsigned OutputBytes=4096;
void *IOMalloc(size_t n) {return malloc(n);}
void IOFree(void *p, size_t) {free(p);}
#include "vp9.inc"

int main() {
    // Full vpcC boxes from single-frame libvpx-vp9 MP4 files (128x96).
    // Supply only this box to simulate players omitting the optional colr atom.
    uint8_t sdr[]={0,0,0,20,'v','p','c','C',1,0,0,0,0,10,0x83,1,1,1,0,0};
    uint8_t hdr[39]={0,0,0,20,'v','p','c','C',1,0,0,0,2,10,0xa3,9,16,9,0,0,
                     0,0,0,19,'c','o','l','r','n','c','l','x',0,1,0,1,0,1,0};
    Session s={};
    auto parse=[&](const uint8_t *ext, unsigned len) {
        ImageDescription d{cc("vp09"),128,96,ext,len};
        assert(parameterSets(&s,d));
        return qcom_iris_v4l2_to_apple_color(s.colorSpace,s.colorYcbcr,s.colorXfer,s.colorQuant);
    };
    auto c=parse(sdr,20);
    assert(qcom_iris_apple_pixel_format(s.tenBit,c.full_range)==cc("420f"));
    assert(c.color_primaries && !strcmp(c.color_primaries,"ITU_R_709_2"));
    c=parse(hdr,20);
    assert(qcom_iris_apple_pixel_format(s.tenBit,c.full_range)==cc("xf20"));
    assert(c.transfer_function && !strcmp(c.transfer_function,"SMPTE_ST_2084_PQ"));
    assert(c.ycbcr_matrix && !strcmp(c.ycbcr_matrix,"ITU_R_2020"));
    c=parse(hdr,39); // explicit nclx overrides even a conflicting full-range flag
    assert(!c.full_range && s.colorSpace==QcomV4l2ColorspaceRec709 && s.colorXfer==QcomV4l2Xfer709);
    hdr[31]='c'; hdr[23]=18; // nclc does not carry a range
    c=parse(hdr,38);
    assert(c.full_range && s.colorSpace==QcomV4l2ColorspaceRec709);
    hdr[8]=0; c=parse(hdr,20); assert(!c.valid && s.tenBit);
    hdr[8]=1; hdr[3]=16; c=parse(hdr,16); assert(!c.valid && s.tenBit);
    hdr[3]=20; hdr[14]=0xa2; c=parse(hdr,20);
    assert(!c.full_range && c.transfer_function && !strcmp(c.transfer_function,"SMPTE_ST_2084_PQ"));
    puts("VP9: 8/10-bit vpcC, range, PQ, colr precedence and legacy records passed");
}
