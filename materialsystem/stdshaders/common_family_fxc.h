// Shader families (tometal/DESIGN.md): one program for every combo of a shader. devtools/shaderfamilies/family.py defines
// each combo as an element of g_FamilyCombo, FB_<combo> (the combo is not 0) as g_FamilyBool<i> for the combos a
// FAMILY_BOOL line names, and FI_<combo> as g_FamilyInt<i> for a FAMILY_INT line's; tometal fills them from the combo
// a draw selects.
#ifndef COMMON_FAMILY_FXC_H_
#define COMMON_FAMILY_FXC_H_

const float4 g_FamilyCombo[FAMILY_COMBO_REGS] : register( FAMILY_COMBO_REG );
const bool g_FamilyBool0 : register( b0 );
const bool g_FamilyBool1 : register( b1 );
const bool g_FamilyBool2 : register( b2 );
const bool g_FamilyBool3 : register( b3 );
const bool g_FamilyBool4 : register( b4 );
const bool g_FamilyBool5 : register( b5 );
const bool g_FamilyBool6 : register( b6 );
const bool g_FamilyBool7 : register( b7 );
const bool g_FamilyBool8 : register( b8 );
const bool g_FamilyBool9 : register( b9 );
const bool g_FamilyBool10 : register( b10 );
const bool g_FamilyBool11 : register( b11 );
const bool g_FamilyBool12 : register( b12 );
const bool g_FamilyBool13 : register( b13 );
const bool g_FamilyBool14 : register( b14 );
const bool g_FamilyBool15 : register( b15 );
const int g_FamilyInt0 : register( i0 );
const int g_FamilyInt1 : register( i1 );
const int g_FamilyInt2 : register( i2 );
const int g_FamilyInt3 : register( i3 );
const int g_FamilyInt4 : register( i4 );
const int g_FamilyInt5 : register( i5 );
const int g_FamilyInt6 : register( i6 );
const int g_FamilyInt7 : register( i7 );
const int g_FamilyInt8 : register( i8 );
const int g_FamilyInt9 : register( i9 );
const int g_FamilyInt10 : register( i10 );
const int g_FamilyInt11 : register( i11 );
const int g_FamilyInt12 : register( i12 );
const int g_FamilyInt13 : register( i13 );
const int g_FamilyInt14 : register( i14 );
const int g_FamilyInt15 : register( i15 );

#endif // COMMON_FAMILY_FXC_H_

#ifdef BICUBIC_LIGHTMAP
// Cubic B-spline filtering on the 1024 by 512 lightmap atlas. Combine
// adjacent weights so four bilinear reads cover the 4 by 4 footprint.
float3 FamilyLightMapSample( sampler lightmap, float2 uv )
{
#if BICUBIC_LIGHTMAP
    float2 size = float2( 1024, 512 );
    float2 p = uv * size + 0.5;
    float2 f = frac( p );
    float2 base = p - f;
    float2 w0 = ( 1 + f * ( -3 + f * ( 3 - f ) ) ) / 6;
    float2 w1 = ( 4 + f * f * ( -6 + 3 * f ) ) / 6;
    float2 w2 = ( 1 + f * ( 3 + f * ( 3 - 3 * f ) ) ) / 6;
    float2 w3 = f * f * f / 6;
    float2 lo = w0 + w1;
    float2 hi = w2 + w3;
    float2 a = ( base + w1 / lo - 1.5 ) / size;
    float2 b = ( base + w3 / hi + 0.5 ) / size;
    float3 top = lo.x * tex2D( lightmap, a ).rgb + hi.x * tex2D( lightmap, float2( b.x, a.y ) ).rgb;
    float3 bottom = lo.x * tex2D( lightmap, float2( a.x, b.y ) ).rgb + hi.x * tex2D( lightmap, b ).rgb;
    return lo.y * top + hi.y * bottom;
#else
    return tex2D( lightmap, uv ).rgb;
#endif
}
#endif
