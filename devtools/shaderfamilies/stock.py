"""Reconcile the checked-in HLSL with the builds described by stdshaders/include/."""
import re


def water(name, text):
    # water.cpp supplies camera position at c9 (expensive) or c4 (cheap).
    # Both vertex shaders also pass world position for height and radial fog.
    if name == "water_vs20":
        text = re.sub(r"float\s+W\s*:\s*TEXCOORD3;", "float4 worldPosW : TEXCOORD3;", text)
        text = text.replace("o.W =", "o.worldPosW.w =")
        return text.replace("o.fogFactorW = CalcFog", "o.worldPosW.xyz = vWorldPos;\n    o.fogFactorW = CalcFog")
    if name == "watercheap_vs20":
        text = text.replace("struct VS_OUTPUT\n{", "struct VS_OUTPUT\n{\n    float3 worldPos : TEXCOORD7;")
        return text.replace("o.worldVertToEyeVector =", "o.worldPos = worldPos;\n    o.worldVertToEyeVector =")
    if name == "water_ps20b":
        text = re.sub(r"float\s+W\s*:\s*TEXCOORD3;", "float4 worldPosW : TEXCOORD3;", text)
        text = text.replace("params.w = i.W;", "params.w = i.worldPosW.w;")
        text = text.replace("struct PS_INPUT", "const float3 g_EyePos : register( c9 );\nstruct PS_INPUT")
        text = text.replace("return FinalOutput( float4( result.rgb", """
    fogFactor = CalcPixelFogFactor( PIXELFOGTYPE, g_PixelFogParams, g_EyePos.z, i.worldPosW.z, i.vProjPos.z );
    return FinalOutput( float4( result.rgb""")
        # Keep a single call signature even for the water without a base texture.
        return re.sub(r"#if BASETEXTURE\s+((?:in )?sampler BaseTextureSampler,\s+in sampler LightmapSampler,|BaseTextureSampler,\s+LightmapSampler,)\s*#endif", r"\1", text)
    if name == "watercheap_ps20b":
        text = text.replace("struct PS_INPUT\n{", """const float3 g_EyePos : register( c4 );
struct PS_INPUT
{
    float3 worldPos : TEXCOORD7;""")
        return re.sub(r"#if \(PIXELFOGTYPE == PIXEL_FOG_TYPE_RANGE\).*?#endif", """
    float fogFactor = CalcPixelFogFactor( PIXELFOGTYPE, g_PixelFogParams, g_EyePos.z, i.worldPos.z, i.vRefract_W_ProjZ.w );""", text, flags=re.S)
    return text


def source(cfg, lines):
    text = "".join(lines)
    text = water(cfg.name, text)
    if cfg.name == "lightmappedgeneric_ps20b":
        text = text.replace("= LightMapSample( LightmapSampler,", "= FamilyLightMapSample( LightmapSampler,")
    if cfg.name == "spritecard_ps20b":
        # The compile-time guard spans only the first half of if/else.
        text = text.replace("#if ADDBASETEXTURE2\n\tif ( bAddBaseTexture2 )", "if ( bAddBaseTexture2 )")
        text = text.replace("\telse\n#endif\n\t{\n#if ADDSELF", "\telse\n\t{\n#if ADDSELF")
    if cfg.name == "refract_ps20b":
        # BLUR ranges from 0 to 1. The preceding branch already handles 1.
        text = text.replace("#elif (BLUR>0)", "#elif 0")
    if ("PIXELFOGTYPE", 0, 2) in cfg.dynamic:
        # GetPixelFogCombo1(true) selects radial fog at index 2. Compute
        # distance before projection, using the full eye and world positions.
        if cfg.name.startswith("vertexlit_and_unlit_generic"):
            z = "i.worldPos_projPosZ.w" if "_bump_" in cfg.name else "i.projPos.z"
            start = text.rindex("float fogFactor = CalcPixelFogFactorConst")
            end = text.index(";", text.index("return FinalOutputConst", start)) + 1
            if "_bump_" in cfg.name:
                start = text.rindex("#if defined(SHADER_MODEL_PS_2_0)", 0, start)
                end = text.index("#endif", end) + len("#endif")
            text = text[:start] + f"""
    float fogFactor = CalcPixelFogFactor( PIXELFOGTYPE, g_FogParams, g_EyePos.z, i.worldPos_projPosZ.z, {z} );
    if ( PIXELFOGTYPE == PIXEL_FOG_TYPE_HEIGHT )
        alpha = lerp( alpha, fogFactor, g_fWriteWaterFogToDestAlpha );
    return FinalOutput( float4( result.rgb, alpha ), fogFactor, PIXELFOGTYPE, TONEMAP_SCALE_LINEAR, g_fWriteDepthToAlpha, {z} );""" + text[end:]
        elif cfg.name == "eye_refract_ps20b":
            text = text.replace("CalcPixelFogFactorConst( g_fPixelFogType,", "CalcPixelFogFactor( PIXELFOGTYPE,")
            text = text.replace("FinalOutputConst( result, fogFactor, g_fPixelFogType,", "FinalOutput( result, fogFactor, PIXELFOGTYPE,")
        text = text.replace("if( iPIXELFOGTYPE == PIXEL_FOG_TYPE_RANGE )",
                            "if( iPIXELFOGTYPE == PIXEL_FOG_TYPE_RANGE || iPIXELFOGTYPE == 2 )")
        text = text.replace("float CalcPixelFogFactor( int", """
float FamilyRadialFog( float4 params, float3 eye, float3 world )
{
    return max( 0, min( params.z, saturate( length( eye - world ) * params.w - params.x ) ) );
}

float CalcPixelFogFactor( int""")
        def radial(m):
            params, eye, world = m.groups()
            return f"( PIXELFOGTYPE == 2 ? FamilyRadialFog( {params}, {eye}.xyz, {world}.xyz ) : {m[0]} )"
        text = re.sub(r"CalcPixelFogFactor\(\s*PIXELFOGTYPE,\s*(\w+),\s*([\w.]+)\.z,\s*([\w.]+)\.z,[^()]*\)", radial, text)
    return text.splitlines(keepends=True)
