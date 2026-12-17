#define MAX_DIM 4097
#define MAX_SAMPLES 4

layout(set = 0, binding = 0) uniform sampler2D source[2];
layout(set = 0, binding = 1, std430) buffer restrict Config
{
	// foveation parameters
	uint x[2*MAX_DIM];
	uint y[2*MAX_DIM];
} ubo;

float from_linear_to_srgb_channel(float value)
{
	if (value < 0.0031308) {
		return 12.92 * value;
	} else {
		return 1.055 * pow(value, 1.0 / 2.4) - 0.055;
	}
}

vec3 from_linear_to_srgb(vec3 linear_rgb)
{
	return vec3(
		from_linear_to_srgb_channel(linear_rgb.r),
		from_linear_to_srgb_channel(linear_rgb.g),
		from_linear_to_srgb_channel(linear_rgb.b)
	);
}

vec4 sample_foveated(uint ix, uint iy, uint iz)
{
	uint ymin = ubo.y[MAX_DIM * iz + iy];
	uint ymax = ubo.y[MAX_DIM * iz + iy + 1];
	if (ymin > ymax)
	{
		uint tmp = ymin;
		ymin = ymax;
		ymax = tmp;
	}

	uint xmin = ubo.x[MAX_DIM * iz + ix];
	uint xmax = ubo.x[MAX_DIM * iz + ix + 1];

#ifdef WIVRN_LINEAR_RESAMPLE
	const ivec2 source_size = textureSize(source[iz], 0);
	uint min_x = min(min(xmin, xmax), uint(source_size.x - 1));
	uint min_y = min(ymin, uint(source_size.y - 1));
	xmax = max(max(xmin, xmax), min_x + 1);
	ymax = max(ymax, min_y + 1);
	xmin = min_x;
	ymin = min_y;
#endif
	uint xstep = (xmax - xmin + MAX_SAMPLES - 1) / MAX_SAMPLES;
	uint ystep = (ymax - ymin + MAX_SAMPLES - 1) / MAX_SAMPLES;

	vec4 colour = vec4(0);
	uint count = 0;
	for (uint y = ymin ; y < ymax; y += ystep) {
		for (uint x = xmin ; x < xmax; x += xstep) {
			colour += texelFetch(source[iz], ivec2(x, y), 0);
			++count;
		}
	}
	colour /= max(count, 1);
	return colour;
}
