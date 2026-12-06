// SPDX-License-Identifier: GPL-3.0-or-later
//
// MAKO Scaler for the D3D11 renderer, as one pixel shader pass over the RGB
// that the color conversion shader already produced. It is a port of MAKO's
// spatial reconstruction compute shader
// (https://github.com/eugeniosegala/MAKO,
// engine/mako-render/src/shaders/spatial_scaling.comp): a clamped
// sharpened-cubic reconstruction with contrast-aware anti-ringing and a
// bounded local sharpening term. The arithmetic is MAKO's FP32 path.
//
// MAKO folds the two inner cubic taps of each axis into one bilinear sample,
// which GPUs place to only 1/256 of a texel. Sharpening amplifies that error
// to more than an 8-bit step at some scale ratios. This version loads all 16
// taps instead. Four of them are the center texels the rest of the pass
// needs anyway, so it is 16 loads in place of 9 samples and 4 loads, and it
// matches the libplacebo version of the shader.
//
// The pass renders straight into the destination rectangle of the back
// buffer. Like MAKO, it works on the stream's own encoding, so PQ frames use
// the same shader. DITHER_OUTPUT selects the variant that quantizes for a
// display with fewer bits than the stream.

Texture2D<float4> sourceTexture : register(t0);

struct ShaderInput
{
    float4 pos : SV_POSITION;
    float2 tex : TEXCOORD0;
};

// b0 and b1 belong to the color conversion and dithering shaders, and stay
// bound across frames, so the scaler uses its own slot.
cbuffer MAKO_CONST_BUF : register(b2)
{
    float4 sizes; // source width/height, output width/height
    float sharpness; // 0-1
    float ditherLevels;
    int2 dstOffset;
};

#include "d3d11_dither.hlsli"

float luma(float3 color)
{
    return dot(color, float3(0.2126f, 0.7152f, 0.0722f));
}

// Out-of-range loads return zero, so clamp to the edge as MAKO's sampler does
float4 sourceTexel(int2 coordinate)
{
    return sourceTexture.Load(int3(clamp(coordinate, int2(0, 0), int2(sizes.xy) - 1), 0));
}

float4 cubicRow(int2 base, int row, float4 horizontalWeights)
{
    return sourceTexel(base + int2(-1, row)) * horizontalWeights.x +
           sourceTexel(base + int2(0, row)) * horizontalWeights.y +
           sourceTexel(base + int2(1, row)) * horizontalWeights.z +
           sourceTexel(base + int2(2, row)) * horizontalWeights.w;
}

float4 sharpenedCubicWeights(float fraction)
{
    float f2 = fraction * fraction;
    float f3 = f2 * fraction;
    // Catmull-Rom uses a tension of 0.5. A higher tension establishes a
    // crisper reconstruction before the separately configurable sharpening
    // pass while the local clamp and anti-ringing logic below bound halos.
    const float reconstructionTension = 0.8f;
    return float4(
        reconstructionTension * (-fraction + 2.0f * f2 - f3),
        1.0f + (reconstructionTension - 3.0f) * f2 + (2.0f - reconstructionTension) * f3,
        reconstructionTension * fraction + (3.0f - 2.0f * reconstructionTension) * f2 + (reconstructionTension - 2.0f) * f3,
        reconstructionTension * (-f2 + f3)
    );
}

float4 main(ShaderInput input) : SV_TARGET
{
    // The viewport starts at the destination rectangle, but SV_Position is
    // relative to the whole render target. It already sits on the pixel
    // center, which MAKO adds by hand.
    float2 outputPosition = input.pos.xy - float2(dstOffset);
    float2 sourcePosition = outputPosition * sizes.xy / sizes.zw - 0.5f;
    // When an output pixel sits exactly on a source texel, the 2x2
    // neighborhood below switches to the next pair of rows or columns. GPUs
    // may divide through a reciprocal and land a hair short of the texel,
    // which picks the earlier pair and changes the anti-ringing and
    // sharpening of that whole row. Snap anything within 1/256 of a texel,
    // the precision of MAKO's own linear samples, onto the texel, as the
    // libplacebo version does.
    float2 nearestTexel = floor(sourcePosition + 0.5f);
    sourcePosition = lerp(sourcePosition, nearestTexel,
                          step(abs(sourcePosition - nearestTexel), 1.0f / 256.0f));
    int2 sourceBase = int2(floor(sourcePosition));
    float2 fraction = sourcePosition - floor(sourcePosition);
    float4 horizontalWeights = sharpenedCubicWeights(fraction.x);
    float4 verticalWeights = sharpenedCubicWeights(fraction.y);

    // MAKO's separable 4x4 sharpened-cubic reconstruction
    float4 reconstructed =
        cubicRow(sourceBase, -1, horizontalWeights) * verticalWeights.x +
        cubicRow(sourceBase, 0, horizontalWeights) * verticalWeights.y +
        cubicRow(sourceBase, 1, horizontalWeights) * verticalWeights.z +
        cubicRow(sourceBase, 2, horizontalWeights) * verticalWeights.w;

    float4 center00 = sourceTexel(sourceBase);
    float4 center10 = sourceTexel(sourceBase + int2(1, 0));
    float4 center01 = sourceTexel(sourceBase + int2(0, 1));
    float4 center11 = sourceTexel(sourceBase + int2(1, 1));
    float4 bilinear = lerp(
        lerp(center00, center10, fraction.x),
        lerp(center01, center11, fraction.x),
        fraction.y
    );
    float4 localMinimum = min(min(center00, center10), min(center01, center11));
    float4 localMaximum = max(max(center00, center10), max(center01, center11));
    reconstructed = clamp(reconstructed, localMinimum, localMaximum);

    float minimumLuma = min(
        min(luma(center00.rgb), luma(center10.rgb)),
        min(luma(center01.rgb), luma(center11.rgb))
    );
    float maximumLuma = max(
        max(luma(center00.rgb), luma(center10.rgb)),
        max(luma(center01.rgb), luma(center11.rgb))
    );
    float contrast = maximumLuma - minimumLuma;
    float ringingRisk = smoothstep(0.06f, 0.30f, contrast);
    float3 baseColor = lerp(reconstructed.rgb, bilinear.rgb, ringingRisk * 0.22f);

    float3 localAverage = 0.25f * (
        center00.rgb + center10.rgb + center01.rgb + center11.rgb
    );
    float horizontalEdge =
        abs(luma(center10.rgb) - luma(center00.rgb)) +
        abs(luma(center11.rgb) - luma(center01.rgb));
    float verticalEdge =
        abs(luma(center01.rgb) - luma(center00.rgb)) +
        abs(luma(center11.rgb) - luma(center10.rgb));
    float edgeDirectionConfidence = abs(horizontalEdge - verticalEdge) /
        (horizontalEdge + verticalEdge + 0.0001f);
    const float sharpeningBaseline = 3.0f;
    float sharpeningGain = sharpeningBaseline * sharpness *
        lerp(0.18f, 0.32f, edgeDirectionConfidence) *
        lerp(1.0f, 0.55f, ringingRisk);
    float3 sharpened = baseColor + (baseColor - localAverage) * sharpeningGain;

    // Scale the contrast-relative sharpening envelope with the threefold
    // baseline, but never permit the unbounded overshoot that produces bright
    // halos around UI and text.
    float3 envelope = sharpeningBaseline * (0.02f + contrast * 0.08f);
    sharpened = clamp(sharpened, localMinimum.rgb - envelope, localMaximum.rgb + envelope);

    // The back buffer is UNORM, so the envelope's overshoot would be clipped
    // there anyway. Clipping here keeps the dither variant identical.
    float3 color = saturate(sharpened);

#ifdef DITHER_OUTPUT
    return float4(orderedDither(min16float3(color), input.pos.xy, ditherLevels), 1.0f);
#else
    return float4(color, 1.0f);
#endif
}
