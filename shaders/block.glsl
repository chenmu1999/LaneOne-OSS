// One invocation per 4x4 block. Vulkan's typed image view provides components
// in logical RGBA order for both B8G8R8A8 and R8G8B8A8 memory layouts.
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 0) uniform sampler2D sourceImage;
layout(push_constant) uniform Params { uint srgb; } params;

vec3 pixels[16];

vec3 readPixel(ivec2 p) {
    vec3 c = texelFetch(sourceImage, p, 0).rgb;
    // Normally a compatible UNORM view already supplies code values. With a
    // restricted sRGB-only format list the TMU decodes to linear light first.
    if (params.srgb != 0u) {
        c = mix(1.055 * pow(max(c, vec3(0)), vec3(1.0 / 2.4)) - 0.055,
                12.92 * c, lessThanEqual(c, vec3(0.0031308)));
    }
    return round(clamp(c, 0.0, 1.0) * 255.0);
}

bool loadBlock(out uint index, out vec3 lo, out vec3 hi, out vec3 mean) {
    ivec2 size = textureSize(sourceImage, 0);
    uvec2 grid = (uvec2(size) + 3u) / 4u;
    uvec2 b = gl_GlobalInvocationID.xy;
    if (any(greaterThanEqual(b, grid))) return false;
    index = b.y * grid.x + b.x;
    lo = vec3(255);
    hi = vec3(0);
    mean = vec3(0);
    for (int i = 0; i < 16; ++i) {
        ivec2 p = ivec2(b) * 4 + ivec2(i & 3, i >> 2);
        vec3 c = readPixel(min(p, size - 1));
        pixels[i] = c;
        lo = min(lo, c);
        hi = max(hi, c);
        mean += c;
    }
    mean *= 1.0 / 16.0;
    return true;
}

float sq(vec3 v) { return dot(v, v); }
