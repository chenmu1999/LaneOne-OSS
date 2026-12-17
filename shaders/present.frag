#version 440 core
layout(binding = 0) uniform sampler2D frame;
layout(location = 0) uniform bool encodeSRGB;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

vec3 toSRGB(vec3 x) {
    return mix(1.055 * pow(max(x, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055,
               12.92 * x, lessThanEqual(x, vec3(0.0031308)));
}

void main() {
    vec3 rgb = texture(frame, uv).rgb;
    // sRGB textures are decoded by the TMU. Re-encode for a non-sRGB
    // default framebuffer, leaving a UNORM source completely untouched.
    color = vec4(encodeSRGB ? toSRGB(rgb) : rgb, 1.0);
}
