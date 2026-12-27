// SPDX-FileCopyrightText: 2026 God Hand: Rearmed (K)
// SPDX-License-Identifier: GPL-3.0+
//
// The game's screen effects (compat/NativeScreen.cpp; the tech deck's claude/copies-map.md), one SCR_ macro a pass. A pass
// fills its viewport, from 0, 0; "PS2 pixels" are the game's 512 x 448, whatever the resolution.

layout(push_constant) uniform PC
{
	vec4 Picture;  // the picture's size in pixels (512 x 448 scaled), 1 / its texture's size
	vec4 Value;
	uvec4 Taps[4]; // the glow's blur: 16 bits each, weight | (offset + 128) << 8
};

#if defined(FAN_VERTEX_SHADER) // a haze puff: its middle Value.xy, strength Value.z, its corners in Taps, in PS2 pixels

layout(location = 0) out float strength;

void main()
{
	const int corner = gl_VertexIndex % 3, i = (gl_VertexIndex / 3 + corner - 1) & 3;
	const vec2 p = corner == 0 ? Value.xy : uintBitsToFloat((i & 1) == 0 ? Taps[i >> 1].xy : Taps[i >> 1].zw);
	strength = corner == 0 ? Value.z : 0.0f;
	gl_Position = vec4(p / vec2(256.0f, 224.0f) - 1.0f, 0.0f, 1.0f);
}

#elif defined(PICTURE_FAN_VERTEX_SHADER) // ps2_native_screen.h kScreenFan, its words in Taps

layout(location = 0) out vec3 from; // PS2 pixels; its share
layout(location = 1) flat out vec3 tint;

uint Word(int i) { return Taps[i >> 2][i & 3]; }
vec2 Point(int i) { return vec2(ivec2(int(Word(i)) << 16, int(Word(i))) >> 16) / 16.0f; }

void main()
{
	const int corner = gl_VertexIndex % 3, i = corner == 0 ? 0 : 1 + ((gl_VertexIndex / 3 + corner - 1) & 3);
	const vec2 p = Point(i);
	from = vec3(p + Point(5 + i), float((Word(12) >> (i == 0 ? 0 : 8)) & 255u) / 128.0f);
	tint = vec3(uvec3(Word(11), Word(11) >> 8, Word(11) >> 16) & 255u) / 128.0f;
	gl_Position = vec4(p / vec2(256.0f, 224.0f) - 1.0f, float((Word(10) >> (i == 0 ? 0 : 16)) & 65535u) / 4294967296.0f, 1.0f);
}

#elif defined(ZOOM_VERTEX_SHADER) // four triangles around a point (Taps[0].xy): it stays, the corners come from Taps[0].z inside the picture

layout(location = 0) out vec2 from; // PS2 pixels

void main()
{
	const int corner = gl_VertexIndex % 3, i = (gl_VertexIndex / 3 + corner - 1) & 3;
	const vec2 size = vec2(512.0f, 448.0f), side = vec2(i == 1 || i == 2 ? 1.0f : 0.0f, i >= 2 ? 1.0f : 0.0f);
	const vec4 zoom = uintBitsToFloat(Taps[0]);
	const vec2 p = corner == 0 ? zoom.xy : side * size;
	from = corner == 0 ? zoom.xy : p + zoom.z * (1.0f - 2.0f * side);
	gl_Position = vec4(p * 2.0f / size - 1.0f, 0.0f, 1.0f);
}

#elif defined(SQUARE_VERTEX_SHADER) // a haze lens, 40 x 50 PS2 pixels around Value.xy

void main()
{
	const vec2 corner = vec2(gl_VertexIndex == 1 || gl_VertexIndex > 3 ? 20.0f : -20.0f, gl_VertexIndex == 2 || gl_VertexIndex == 3 || gl_VertexIndex == 5 ? 25.0f : -25.0f);
	gl_Position = vec4((Value.xy + corner) / vec2(256.0f, 224.0f) - 1.0f, 0.0f, 1.0f);
}

#elif defined(VERTEX_SHADER)

void main()
{
	gl_Position = vec4(gl_VertexIndex == 1 ? 3.0f : -1.0f, gl_VertexIndex == 2 ? 3.0f : -1.0f, 0.0f, 1.0f);
#if defined(FILL)
	gl_Position.z = Picture.x;
#endif
}

#else

layout(set = 0, binding = 0) uniform sampler2D A;
layout(set = 0, binding = 1) uniform sampler2D B;
layout(set = 0, binding = 2) uniform sampler2D Table; // 256 x 1
layout(set = 0, binding = 3) uniform sampler2D C;
layout(location = 0) out vec4 o;
#if defined(SCR_HAZE_PUFF)
layout(location = 0) in float strength;
#elif defined(SCR_ZOOM) || defined(SCR_ZOOM_ADD)
layout(location = 0) in vec2 from;
#elif defined(SCR_FAN) || defined(SCR_FAN_ADD)
layout(location = 0) in vec3 from;
layout(location = 1) flat in vec3 tint;
#endif

// The depth of field. The game's table gives the blurred picture's share by distance, a step every 32 of the PS2's 16-bit
// depth (6553 / metres); between steps it is interpolated. A step: 223 - z / 32; nearer than z 0x1C00 (0.9 m) the table's end.
// A cutscene's focus blurs what is nearer than a distance instead: its table ends at step Value.x, sharp from there on.
float Step(sampler2D depth, ivec2 at)
{
	return 223.5f - texelFetch(depth, at, 0).r * (4294967296.0f / 32.0f); // a step's middle: the table's texel centre + 0.5
}
float Share(float s)
{
	if (s > Value.x + 0.5f)
		return 0.0f;
	return texture(Table, vec2((s < -0.5f ? 224.5f : clamp(s, 0.0f, Value.x) + 0.5f) / 256.0f, 0.5f)).r * (255.0f / 128.0f);
}

// The pixel at p, one of n x n samples i: on a pixel's edge, the one away from the samples' middle (their mean stays there).
ivec2 Pixel(vec2 p, ivec2 i, int n)
{
	return ivec2(mix(floor(p), ceil(p) - 1.0f, lessThan(i, ivec2(n / 2))));
}

void main()
{
	const ivec2 at = ivec2(gl_FragCoord.xy);

#if defined(SCR_DEPTH_SMALL) // A the picture, B its depth -> 256 x 256: the colour, its share
	// the PS2's blur takes in the whole picture: what stands sharp before a blurred background leaves a soft edge on it (its look,
	// kept: K). Value.y: only what is to be blurred
	const vec2 size = Picture.xy / 256.0f, first = vec2(at) * size;
	const int n = clamp(int(ceil(size.x * 0.5f)), 4, 8);
	vec4 sum = vec4(0.0f);
	for (int y = 0; y < n; y++)
		for (int x = 0; x < n; x++)
		{
			const ivec2 p = Pixel(first + size * (vec2(x, y) + 0.5f) / float(n), ivec2(x, y), n);
			const float share = Share(Step(B, p));
			sum += vec4(texelFetch(A, p, 0).rgb * (Value.y > 0.0f ? share : 1.0f), share);
		}
	o = sum / float(n * n);

#elif defined(SCR_DEPTH_BLUR) // 256 x 256 -> the same: as wide as the PS2's two half-texel copies, centred
	const vec2 p = gl_FragCoord.xy / 256.0f, d = vec2(0.42f, 0.57f) / 256.0f;
	o = 0.25f * (texture(A, p + d) + texture(A, p - d) + texture(A, p + vec2(d.x, -d.y)) + texture(A, p + vec2(-d.x, d.y)));

#elif defined(SCR_DEPTH_OVER) // A the blurred copy -> over the picture by its share
	o = texture(A, gl_FragCoord.xy / Picture.xy);

#elif defined(SCR_FOCUS_OVER) // A the blurred copy of the foreground alone (Value.y), B the depth, C the blurred copy -> over the picture
	// the PS2 cuts the blurred foreground out sharply; here its edge is soft: over what is behind it, and that through its own rim
	const vec2 p = gl_FragCoord.xy / Picture.xy;
	const vec4 blurred = texture(A, p);
	const float s = Step(B, at);
	float share = Share(s);
	vec3 colour = blurred.rgb / max(blurred.a, 1.0e-4f);
	if (s > Value.x + 0.5f)
		share = blurred.a;
	else if (blurred.a < share)
		colour = (blurred.rgb + (texture(C, p).rgb - blurred.rgb) * ((share - blurred.a) / max(1.0f - blurred.a, 1.0e-4f))) / share;
	o = vec4(colour, share);

#elif defined(SCR_LAST) // A the last shown picture -> over this one, its share Value.x; soft over 2 PS2 pixels, as the PS2's copy
	const vec2 d = 0.5f * Picture.xy / vec2(512.0f, 448.0f);
	o = vec4(0.25f * (texture(A, (gl_FragCoord.xy + d) * Picture.zw) + texture(A, (gl_FragCoord.xy - d) * Picture.zw) +
						 texture(A, (gl_FragCoord.xy + vec2(d.x, -d.y)) * Picture.zw) +
						 texture(A, (gl_FragCoord.xy + vec2(-d.x, d.y)) * Picture.zw)).rgb, Value.x);

#elif defined(SCR_TONE) // A a copy of the picture -> over it: the table's colour for its green
	o = texelFetch(Table, ivec2(int(texelFetch(A, at, 0).g * 255.0f + 0.5f), 0), 0) * vec4(1.0f, 1.0f, 1.0f, 255.0f / 128.0f);

#elif defined(SCR_HAZE_PUFF) // the haze's strength, 256 x 224: the puffs one over the other, as the PS2 blends them
	o = vec4(1.0f, 1.0f, 1.0f, strength);

#elif defined(SCR_HAZE) // A a copy of the picture, B the haze's strength -> over the picture: a small see-through lens of hot air
	// God Hand's lens (the copy enlarged, shrunk or turned around its middle: times the complex number Value.zw), drawn and moved as
	// San Andreas' heat haze
	const vec2 scale = Picture.xy / vec2(512.0f, 448.0f), d = gl_FragCoord.xy / scale - Value.xy;
	const float haze = min(texture(B, gl_FragCoord.xy / Picture.xy).r * 2.0f, 1.0f);
	const vec2 from = gl_FragCoord.xy + vec2(d.x * Value.z - d.y * Value.w, d.x * Value.w + d.y * Value.z) * scale;
	o = vec4(textureLod(A, clamp(from, vec2(0.5f), Picture.xy - 0.5f) * Picture.zw, 0.0f).rgb, haze * 0.314f);

#elif defined(SCR_ZOOM_SMALL) // A the picture -> 256 x 224, a pixel the mean of its 2 x 2 PS2 pixels
	const vec2 size = Picture.xy / vec2(256.0f, 224.0f), p = gl_FragCoord.xy * size, d = 0.25f * size;
	o = vec4(0.25f * (texture(A, (p + d) * Picture.zw) + texture(A, (p - d) * Picture.zw) + texture(A, (p + vec2(d.x, -d.y)) * Picture.zw) +
						 texture(A, (p + vec2(-d.x, d.y)) * Picture.zw)).rgb, 0.0f);

#elif defined(SCR_ZOOM) || defined(SCR_ZOOM_ADD) // A the small copy or the last shown picture -> over the picture, tinted Value.rgb, its share
	// Value.a; or added to it. Rounded down at every step, as the PS2: the last picture comes back each frame, and a layer or three add up
	const vec3 c = floor(floor(texture(A, from / vec2(512.0f, 448.0f) * Picture.zw).rgb * 255.0f + 0.01f) * Value.rgb);
#if defined(SCR_ZOOM)
	o = vec4(c / 255.0f, Value.a);
#else
	o = vec4(floor(c * Value.a) / 255.0f, 0.0f);
#endif

#elif defined(SCR_FAN) || defined(SCR_FAN_ADD) // A the last shown picture or the small copy -> over this one, or added to it
	const vec3 c = texture(A, from.xy / vec2(512.0f, 448.0f) * Picture.zw).rgb * tint;
#if defined(SCR_FAN)
	o = vec4(c, from.z);
#else
	o = vec4(c * from.z, 0.0f);
#endif

#elif defined(SCR_FILL) // Value over the picture
	o = Value;

#elif defined(SCR_FILL_ADD)
	o = vec4(Value.rgb * Value.a, 0.0f);

#elif defined(SCR_MOVIE) // A a movie's frame -> the picture: Value.xy its pixels for one of ours, Value.zw 1 / its size, Picture.zw its pixel at our corner
	// Catmull-Rom, its middle two pixels each way in one sample
	const vec2 p = gl_FragCoord.xy * Value.xy + Picture.zw, c = floor(p - 0.5f) + 0.5f, f = p - c;
	const vec2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f)), w3 = f * f * (-0.5f + 0.5f * f);
	const vec2 w2 = f * (0.5f + f * (2.0f - 1.5f * f)), w12 = 1.0f - w0 - w3;
	const vec2 p0 = (c - 1.0f) * Value.zw, p12 = (c + w2 / w12) * Value.zw, p3 = (c + 2.0f) * Value.zw;
	const vec3 sum = (texture(A, vec2(p0.x, p0.y)).rgb * w0.x + texture(A, vec2(p12.x, p0.y)).rgb * w12.x + texture(A, vec2(p3.x, p0.y)).rgb * w3.x) * w0.y +
		(texture(A, vec2(p0.x, p12.y)).rgb * w0.x + texture(A, vec2(p12.x, p12.y)).rgb * w12.x + texture(A, vec2(p3.x, p12.y)).rgb * w3.x) * w12.y +
		(texture(A, vec2(p0.x, p3.y)).rgb * w0.x + texture(A, vec2(p12.x, p3.y)).rgb * w12.x + texture(A, vec2(p3.x, p3.y)).rgb * w3.x) * w3.y;
	o = vec4(p.x < 0.0f || p.x * Value.z > 1.0f ? vec3(0.0f) : sum, 1.0f);

#elif defined(SCR_SHOW) // A the finished picture -> the shown one: its own rows by Value.x, those a PS2 row (Value.z pixels) up and down by Value.y
	const int row = int(Value.z + 0.5f), end = int(Picture.y) - 1;
	const vec4 c = texelFetch(A, at, 0);
	o = vec4(c.rgb * Value.x + (texelFetch(A, ivec2(at.x, max(at.y - row, 0)), 0).rgb + texelFetch(A, ivec2(at.x, min(at.y + row, end)), 0).rgb) * Value.y, c.a);

#elif defined(SCR_GLOW_PICK) // A the picture -> 128 x 112: where its alpha (times Value.x: 0..255) is over Value.y, times alpha / 128
	const vec2 scale = Picture.xy / vec2(512.0f, 448.0f);
	const vec2 middle = vec2(at) * vec2(512.0f / 127.0f, 4.0f) + 0.5f;
	const ivec2 maxp = ivec2(Picture.xy) - 1;
	// Deduplicate repeated texels at render scales <= 2x: compute each unique column/row fetch once with exact multiplicity.
	int xs[8]; int xw[8]; int nx = 0;
	for (int x = 0; x < 8; x++)
	{
		const int px = clamp(Pixel((middle + (vec2(x, 0) - 3.5f) * 0.5f) * scale, ivec2(x, 0), 8).x, 0, maxp.x);
		if (nx > 0 && xs[nx - 1] == px) xw[nx - 1]++;
		else { xs[nx] = px; xw[nx] = 1; nx++; }
	}
	int ys[8]; int yw[8]; int ny = 0;
	for (int y = 0; y < 8; y++)
	{
		const int py = clamp(Pixel((middle + (vec2(0, y) - 3.5f) * 0.5f) * scale, ivec2(0, y), 8).y, 0, maxp.y);
		if (ny > 0 && ys[ny - 1] == py) yw[ny - 1]++;
		else { ys[ny] = py; yw[ny] = 1; ny++; }
	}
	vec3 sum = vec3(0.0f);
	for (int j = 0; j < ny; j++)
	{
		vec3 rowSum = vec3(0.0f);
		for (int i = 0; i < nx; i++)
		{
			const vec4 c = texelFetch(A, ivec2(xs[i], ys[j]), 0);
			const float a = c.a * Value.x;
			if (a > Value.y + 0.5f)
				rowSum += min(c.rgb * (a / 128.0f), vec3(1.0f)) * float(xw[i]);
		}
		sum += rowSum * float(yw[j]);
	}
	o = vec4(sum / 64.0f, 0.0f);

#elif defined(SCR_GLOW_BLUR) // 128 x 112 -> the same, along Value.xy, Value.z taps, each rounded down as the PS2's
	vec3 sum = vec3(0.0f);
	for (uint i = 0; i < uint(Value.z); i++)
	{
		const uint t = Taps[i >> 3][(i >> 1) & 3u] >> ((i & 1u) * 16u);
		const ivec2 p = at + ivec2(Value.xy) * (int((t >> 8) & 255u) - 128);
		if (all(greaterThanEqual(p, ivec2(0))) && all(lessThan(p, ivec2(128, 112))))
			sum += floor(floor(texelFetch(A, p, 0).rgb * 255.0f + 0.5f) * float(t & 255u) / 128.0f);
	}
	o = vec4(sum / 255.0f, 0.0f);

#elif defined(SCR_GLOW_ADD) // A the blurred glow -> added to the picture, times Value
	const vec2 p = (gl_FragCoord.xy * vec2(512.0f, 448.0f) / Picture.xy - 0.5f) * vec2(127.0f / 512.0f, 0.25f) + 0.5f;
	o = vec4(texture(A, p / vec2(128.0f, 112.0f)).rgb * Value.rgb, 0.0f);
#endif
}

#endif
