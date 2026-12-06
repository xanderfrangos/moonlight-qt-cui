// SPDX-License-Identifier: GPL-3.0-or-later
//
// MAKO Scaler as an mpv-style user shader for libplacebo. It is a port of
// MAKO's spatial reconstruction compute shader
// (https://github.com/eugeniosegala/MAKO,
// engine/mako-render/src/shaders/spatial_scaling.comp): a clamped
// sharpened-cubic reconstruction with contrast-aware anti-ringing and a
// bounded local sharpening term, in one output-resolution pass.
//
// It hooks the RGB image before linearization, so it works on the stream's
// own encoding (gamma for SDR, PQ for HDR), as MAKO does. It only runs when
// the output covers more pixels than the stream.
//
// MAKO folds the two inner cubic taps into one linear sample. This version
// reads every one of the 16 taps at a texel center instead, which gives the
// same result without depending on how libplacebo filters bound textures.

//!HOOK MAIN
//!BIND HOOKED
//!DESC MAKO Scaler
//!WHEN OUTPUT.w OUTPUT.h * HOOKED.w HOOKED.h * / 1.0 >
//!WIDTH OUTPUT.w
//!HEIGHT OUTPUT.h

// 0.0-1.0. The renderer substitutes the user's setting for this line.
#define SHARPNESS 0.80

float makoLuma(vec3 color) {
    return dot(color, vec3(0.2126, 0.7152, 0.0722));
}

vec4 makoTexel(ivec2 coordinate) {
    ivec2 clamped = clamp(coordinate, ivec2(0), ivec2(HOOKED_size) - ivec2(1));
    return HOOKED_tex((vec2(clamped) + vec2(0.5)) * HOOKED_pt);
}

vec4 sharpenedCubicWeights(float fraction) {
    float f2 = fraction * fraction;
    float f3 = f2 * fraction;
    // Catmull-Rom uses a tension of 0.5. A higher tension establishes a
    // crisper reconstruction before the separately configurable sharpening
    // pass while the local clamp and anti-ringing logic below bound halos.
    const float reconstructionTension = 0.8;
    return vec4(
        reconstructionTension * (-fraction + 2.0 * f2 - f3),
        1.0 + (reconstructionTension - 3.0) * f2 + (2.0 - reconstructionTension) * f3,
        reconstructionTension * fraction + (3.0 - 2.0 * reconstructionTension) * f2 + (reconstructionTension - 2.0) * f3,
        reconstructionTension * (-f2 + f3)
    );
}

vec4 makoRow(ivec2 base, int row, vec4 horizontalWeights) {
    return makoTexel(base + ivec2(-1, row)) * horizontalWeights.x +
           makoTexel(base + ivec2( 0, row)) * horizontalWeights.y +
           makoTexel(base + ivec2( 1, row)) * horizontalWeights.z +
           makoTexel(base + ivec2( 2, row)) * horizontalWeights.w;
}

vec4 hook() {
    // Texture-space position, as FSR1 computes it, so a cropped frame still
    // lines up.
    vec2 sourcePosition = HOOKED_pos * HOOKED_size - vec2(0.5);
    // When an output pixel sits exactly on a source texel, the 2x2
    // neighborhood below switches to the next pair of rows or columns. The
    // interpolated position can land a hair short of the texel and pick the
    // earlier pair, which changes the anti-ringing and sharpening of that
    // whole row. Snap anything within 1/256 of a texel, the precision of
    // MAKO's own linear samples, onto the texel.
    vec2 nearestTexel = floor(sourcePosition + vec2(0.5));
    sourcePosition = mix(sourcePosition, nearestTexel,
                         step(abs(sourcePosition - nearestTexel), vec2(1.0 / 256.0)));
    ivec2 sourceBase = ivec2(floor(sourcePosition));
    vec2 fraction = sourcePosition - floor(sourcePosition);
    vec4 horizontalWeights = sharpenedCubicWeights(fraction.x);
    vec4 verticalWeights = sharpenedCubicWeights(fraction.y);

    vec4 reconstructed =
        makoRow(sourceBase, -1, horizontalWeights) * verticalWeights.x +
        makoRow(sourceBase,  0, horizontalWeights) * verticalWeights.y +
        makoRow(sourceBase,  1, horizontalWeights) * verticalWeights.z +
        makoRow(sourceBase,  2, horizontalWeights) * verticalWeights.w;

    vec4 center00 = makoTexel(sourceBase);
    vec4 center10 = makoTexel(sourceBase + ivec2(1, 0));
    vec4 center01 = makoTexel(sourceBase + ivec2(0, 1));
    vec4 center11 = makoTexel(sourceBase + ivec2(1, 1));
    vec4 bilinear = mix(
        mix(center00, center10, fraction.x),
        mix(center01, center11, fraction.x),
        fraction.y
    );
    vec4 localMinimum = min(min(center00, center10), min(center01, center11));
    vec4 localMaximum = max(max(center00, center10), max(center01, center11));
    reconstructed = clamp(reconstructed, localMinimum, localMaximum);

    float minimumLuma = min(
        min(makoLuma(center00.rgb), makoLuma(center10.rgb)),
        min(makoLuma(center01.rgb), makoLuma(center11.rgb))
    );
    float maximumLuma = max(
        max(makoLuma(center00.rgb), makoLuma(center10.rgb)),
        max(makoLuma(center01.rgb), makoLuma(center11.rgb))
    );
    float contrast = maximumLuma - minimumLuma;
    float ringingRisk = smoothstep(0.06, 0.30, contrast);
    vec3 baseColor = mix(reconstructed.rgb, bilinear.rgb, ringingRisk * 0.22);

    vec3 localAverage = 0.25 * (
        center00.rgb + center10.rgb + center01.rgb + center11.rgb
    );
    float horizontalEdge =
        abs(makoLuma(center10.rgb) - makoLuma(center00.rgb)) +
        abs(makoLuma(center11.rgb) - makoLuma(center01.rgb));
    float verticalEdge =
        abs(makoLuma(center01.rgb) - makoLuma(center00.rgb)) +
        abs(makoLuma(center11.rgb) - makoLuma(center10.rgb));
    float edgeDirectionConfidence = abs(horizontalEdge - verticalEdge) /
        (horizontalEdge + verticalEdge + 0.0001);
    const float sharpeningBaseline = 3.0;
    float sharpeningGain = sharpeningBaseline * float(SHARPNESS) *
        mix(0.18, 0.32, edgeDirectionConfidence) *
        mix(1.0, 0.55, ringingRisk);
    vec3 sharpened = baseColor + (baseColor - localAverage) * sharpeningGain;

    // Scale the contrast-relative sharpening envelope with the threefold
    // baseline, but never permit the unbounded overshoot that produces bright
    // halos around UI and text.
    vec3 envelope = vec3(sharpeningBaseline * (0.02 + contrast * 0.08));
    sharpened = clamp(sharpened, localMinimum.rgb - envelope, localMaximum.rgb + envelope);
    return vec4(sharpened, clamp(reconstructed.a, 0.0, 1.0));
}
