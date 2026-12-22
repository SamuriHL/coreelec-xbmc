#version 300 es
/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

// gles_gui_composite.frag with the colour conversion in one 3D LUT

precision mediump float;
precision mediump sampler3D;
in highp vec2 v_tex;
out vec4 fragColor;
uniform sampler2D u_samp;     // GUI FBO texture (sRGB, premultiplied)
uniform sampler3D u_lut3d;    // sqrt(straight sRGB) -> BT.2020 PQ or HLG code
uniform sampler2D u_hdr;      // HDR overlays, premultiplied, already in the output encoding
uniform float u_hasHdr;       // 1.0 when u_hdr holds content this frame

void main()
{
  vec4 gui = texture(u_samp, v_tex);
  vec4 hdr = vec4(0.0);
  if (u_hasHdr > 0.5)
    hdr = texture(u_hdr, v_tex);

  if (gui.a == 0.0 && hdr.a == 0.0)
    discard;

  vec3 result = vec3(0.0);
  if (gui.a > 0.0)
  {
    vec3 coord = sqrt(min(gui.rgb / gui.a, vec3(1.0)));
    result = texture(u_lut3d, (coord * (LUT3D_SIZE - 1.0) + 0.5) / LUT3D_SIZE).rgb;
  }

  // GUI over the HDR overlays, straight colour out
  float alpha = gui.a;
  if (hdr.a > 0.0)
  {
    alpha = gui.a + hdr.a * (1.0 - gui.a);
    vec3 hdrColor = min(hdr.rgb / hdr.a, vec3(1.0));
    result = (result * gui.a + hdrColor * hdr.a * (1.0 - gui.a)) / alpha;
  }

#ifdef KODI_LIMITED_RANGE
  result = result * ((235.0 - 16.0) / 255.0) + (16.0 / 255.0);
#endif

  // dither the 8-bit output of a fade; the blend multiplies by alpha, so divide the noise by it.
  // Not the GUI draw's pattern: the two would add up
  if (alpha < 1.0)
  {
    highp vec2 k = vec2(0.56984029, 0.75487767);
    highp float n = fract(dot(gl_FragCoord.xy, k)) - 0.5;
    result = clamp(result + n / (255.0 * alpha), 0.0, 1.0);
  }

  fragColor = vec4(result, alpha);
}
