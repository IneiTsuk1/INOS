#version 300 es
precision highp float;
/* One cell: the mean of 4 x 4 pixels. The sampler gives the mean of 2 x 2 at once, between them.
   c[0]: a pixel to the right and down, and to the left and down. c[1]: from where to where the glass is.
   The CPU rounds down, so half a step less. */
uniform vec4 c[5];
uniform sampler2D s;
in vec2 p;
out vec4 o;
vec4 at(vec2 q) { return textureLod(s, clamp(q, c[1].xy, c[1].zw), 0.0); }
void main() {
    vec4 sum = at(p + c[0].xy) + at(p + c[0].zw) + at(p - c[0].xy) + at(p - c[0].zw);
    o = vec4(sum.xyz * 0.25 - 0.00194, 1.0);
}
