// MWSR — MoonlightWeb Super Resolution: the quality mode's sharpening pass, drawn by the Vulkan
// renderer after mwsr-up-planes.glsl.
// Copyright (c) 2026 Bruno Martin <brunoocto@gmail.com>
// SPDX-License-Identifier: MIT
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.
//
// The pass of mwsr-up.hook's quality mode line for line: each pixel away from the mean of its
// cross by the gain, held within the range of itself and that cross. It reads the picture
// mwsr-up-planes.glsl drew into a texture of the target's size, already in the target's colours,
// and only within the output rect, the edges of which it holds as the other ports hold the
// picture's.
//
// Bound by PlVkRenderer:
//   mwsr_up                   the upscaled picture, read texel by texel
//   mwsr_rmin, mwsr_rmax      the first and last pixel of the output rect
//   mwsr_gain                 cpp/mwsr.h's sharpenGain() for this scale, above 0

// No clamp to 0..1 here, unlike the hook: the texture has the target's format, which already holds
// an 8-bit target's range, and a floating-point target (scRGB) has values past 1.0 to keep
vec3 mwsrAt(ivec2 p) {
    return texelFetch(mwsr_up, clamp(p, ivec2(mwsr_rmin), ivec2(mwsr_rmax)), 0).rgb;
}

vec4 mwsrSharpen() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 b = mwsrAt(p + ivec2(0, -1));
    vec3 d = mwsrAt(p + ivec2(-1, 0));
    vec3 c = mwsrAt(p);
    vec3 f = mwsrAt(p + ivec2(1, 0));
    vec3 h = mwsrAt(p + ivec2(0, 1));
    vec3 mean = 0.25 * (b + d + f + h);
    vec3 lo = min(c, min(min(b, d), min(f, h)));
    vec3 hi = max(c, max(max(b, d), max(f, h)));
    return vec4(clamp(c + mwsr_gain * (c - mean), lo, hi), 1.0);
}
