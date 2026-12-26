"""Reconcile the checked-in HLSL with the builds described by stdshaders/include/."""
import re


def source(cfg, lines):
    text = "".join(lines)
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
