#version 450 core
#include "sfe.glsl"
layout(local_size_x = 64) in;
// More storage buffers declared than a stage may bind (16 on some drivers), two of them used: what a shared header
// gives every shader that includes it. The rest are reached only from a function never called.
layout(SFE_SET(0, 0), std430) buffer Block0 { uint values0[]; } block0;
layout(SFE_SET(0, 1), std430) buffer Block1 { uint values1[]; } block1;
layout(SFE_SET(0, 2), std430) buffer Block2 { uint values2[]; } block2;
layout(SFE_SET(0, 3), std430) buffer Block3 { uint values3[]; } block3;
layout(SFE_SET(0, 4), std430) buffer Block4 { uint values4[]; } block4;
layout(SFE_SET(0, 5), std430) buffer Block5 { uint values5[]; } block5;
layout(SFE_SET(0, 6), std430) buffer Block6 { uint values6[]; } block6;
layout(SFE_SET(0, 7), std430) buffer Block7 { uint values7[]; } block7;
layout(SFE_SET(0, 8), std430) buffer Block8 { uint values8[]; } block8;
layout(SFE_SET(0, 9), std430) buffer Block9 { uint values9[]; } block9;
layout(SFE_SET(0, 10), std430) buffer Block10 { uint values10[]; } block10;
layout(SFE_SET(0, 11), std430) buffer Block11 { uint values11[]; } block11;
layout(SFE_SET(0, 12), std430) buffer Block12 { uint values12[]; } block12;
layout(SFE_SET(0, 13), std430) buffer Block13 { uint values13[]; } block13;
layout(SFE_SET(0, 14), std430) buffer Block14 { uint values14[]; } block14;
layout(SFE_SET(0, 15), std430) buffer Block15 { uint values15[]; } block15;
layout(SFE_SET(0, 16), std430) buffer Block16 { uint values16[]; } block16;
layout(SFE_SET(0, 17), std430) buffer Block17 { uint values17[]; } block17;
layout(SFE_SET(0, 18), std430) buffer Block18 { uint values18[]; } block18;
layout(SFE_SET(0, 19), std430) buffer Block19 { uint values19[]; } block19;
layout(SFE_SET(0, 20), std430) buffer Block20 { uint values20[]; } block20;
layout(SFE_SET(0, 21), std430) buffer Block21 { uint values21[]; } block21;
layout(SFE_SET(0, 22), std430) buffer Block22 { uint values22[]; } block22;
layout(SFE_SET(0, 23), std430) buffer Block23 { uint values23[]; } block23;
void neverCalled() {
    block2.values2[0] = 2u;
    block3.values3[0] = 3u;
    block4.values4[0] = 4u;
    block5.values5[0] = 5u;
    block6.values6[0] = 6u;
    block7.values7[0] = 7u;
    block8.values8[0] = 8u;
    block9.values9[0] = 9u;
    block10.values10[0] = 10u;
    block11.values11[0] = 11u;
    block12.values12[0] = 12u;
    block13.values13[0] = 13u;
    block14.values14[0] = 14u;
    block15.values15[0] = 15u;
    block16.values16[0] = 16u;
    block17.values17[0] = 17u;
    block18.values18[0] = 18u;
    block19.values19[0] = 19u;
    block20.values20[0] = 20u;
    block21.values21[0] = 21u;
    block22.values22[0] = 22u;
    block23.values23[0] = 23u;
}
void main() {
    uint i = gl_GlobalInvocationID.x;
    block0.values0[i] = block1.values1[i] * 2u + 1u;
}
