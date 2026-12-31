#version 300 es
precision highp float;
/* The picture times c[0], plus c[1]: a picture, one with less alpha, or only a colour. In all four
   shaders p is a place in the texture `s`, in pixels (the sampler takes them so), except in glass.frag. */
uniform vec4 c[5];
uniform sampler2D s;
in vec2 p;
out vec4 o;
void main() { o = textureLod(s, p, 0.0) * c[0] + c[1]; }
