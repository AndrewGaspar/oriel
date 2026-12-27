// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
//
// What scene.cpp shows, one ray per sample. Metres on the real screen: the origin is the middle of the glass, x goes
// right, y up and z to the viewer. So z > 0 is in front of the glass and z < 0 behind it.
#version 450

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(push_constant) uniform Push
{
	vec4 eye;  // position; w: 0 the left one, 1 the right one
	vec4 fov;  // tangents: left, right, up, down
	vec4 size; // half of the glass; z: seconds; w: metres per pixel on the glass
	ivec4 what; // 0 scene or 1 chart; viewer tracked; samples
}
p;

const vec3 WHITE = vec3(0.9), BLACK = vec3(0.01), GREY = vec3(0.12);

//@TEXT@

//! One line of text, the origin is the left end of its base line. Letters are 7 units high and 6 apart.
bool
text(int line, vec2 at, float height)
{
	const float unit = height / 7.0;
	const ivec2 cell = ivec2(floor(at / unit));
	if (cell.y < 0 || cell.y > 6 || cell.x < 0) {
		return false;
	}
	const int index = cell.x / 6, column = cell.x % 6;
	if (index >= LINES[line].y || column == 5) {
		return false;
	}
	const uvec2 glyph = FONT[TEXT[LINES[line].x + index]];
	const int bit = (6 - cell.y) * 5 + column;
	return ((bit < 32 ? glyph.x >> bit : glyph.y >> (bit - 32)) & 1u) != 0u;
}

bool
centred(int line, vec2 at, float height)
{
	return text(line, at + vec2(float(LINES[line].y * 6 - 1) * height / 14.0, height / 2.0), height);
}

bool
inside(vec2 at, vec2 half_size)
{
	return all(lessThan(abs(at), half_size));
}

//! Lines 5 cm apart on a wall.
vec3
grid(vec2 at, vec3 wall)
{
	const vec2 off = abs(fract(at / 0.05 + 0.5) - 0.5) * 0.05;
	return min(off.x, off.y) < 0.0006 ? vec3(0.45, 0.5, 0.55) : wall;
}

struct Hit
{
	float t;
	vec3 color;
};

//! A box with a word on its front.
void
box(inout Hit hit, vec3 from, vec3 dir, vec3 middle, vec3 half_size, vec3 paint, int word, float height)
{
	const vec3 a = (middle - half_size - from) / dir, b = (middle + half_size - from) / dir;
	const vec3 near = min(a, b), far = max(a, b);
	const float t = max(near.x, max(near.y, near.z));
	if (t < 0.0 || t > min(far.x, min(far.y, far.z)) || t > hit.t) {
		return;
	}
	const vec3 at = from + t * dir - middle;
	hit.t = t;
	hit.color = paint * (t == near.x ? 0.45 : t == near.y ? 0.65 : 1.0);
	if (word >= 0 && t == near.z && centred(word, at.xy, height)) {
		hit.color = BLACK;
	}
}

void
ball(inout Hit hit, vec3 from, vec3 dir, vec3 middle, float radius, vec3 paint)
{
	const vec3 o = from - middle;
	const float a = dot(dir, dir), b = dot(o, dir), d = b * b - a * (dot(o, o) - radius * radius);
	const float t = (-b - sqrt(max(d, 0.0))) / a;
	if (d < 0.0 || t < 0.0 || t > hit.t) {
		return;
	}
	const vec3 normal = (o + t * dir) / radius;
	hit = Hit(t, paint * (0.35 + 0.65 * max(dot(normal, normalize(vec3(-0.4, 0.7, 0.6))), 0.0)));
}

//! The inside of a box whose open side is the glass.
Hit
room(vec3 from, vec3 dir, float depth)
{
	const vec3 wall = vec3(0.03, 0.045, 0.07);
	Hit hit = Hit((-depth - from.z) / dir.z, vec3(0.0));
	hit.color = grid((from + hit.t * dir).xy, wall * 1.6);
	const vec2 side = (sign(dir.xy) * p.size.xy - from.xy) / dir.xy;
	if (side.x > 0.0 && side.x < hit.t) {
		hit = Hit(side.x, grid((from + side.x * dir).yz, wall));
	}
	if (side.y > 0.0 && side.y < hit.t) {
		hit = Hit(side.y, grid((from + side.y * dir).xz, wall * 1.2));
	}
	return hit;
}

//! Two fields on the glass. Only the left eye gets an L in the left one, only the right eye an R in the right one.
bool
which_eye(vec2 at, inout vec3 paint)
{
	const vec2 half_size = vec2(0.016, 0.018);
	for (int i = 0; i < 2; i++) {
		const vec2 on = at - vec2(i == 0 ? -0.018 : 0.018, 0.0);
		if (inside(on, half_size)) {
			paint = int(p.eye.w) == i && centred(i == 0 ? WORD_L : WORD_R, on, 0.024) ? WHITE : BLACK;
			return true;
		}
	}
	return false;
}

//! A light near the top right corner, below the desktop's bar: does the tracker see the viewer?
bool
light(vec2 at, inout vec3 paint)
{
	if (!inside(at - p.size.xy + vec2(0.010, 0.022), vec2(0.004))) {
		return false;
	}
	paint = p.what.y != 0 ? vec3(0.0, 0.7, 0.1) : vec3(0.9, 0.0, 0.0);
	return true;
}

vec3
scene(vec3 from, vec3 dir)
{
	Hit hit = room(from, dir, 0.20);

	box(hit, from, dir, vec3(0.105, -0.045, -0.13), vec3(0.035), vec3(0.15, 0.35, 1.0), WORD_BACK, 0.012);
	box(hit, from, dir, vec3(0.0, -0.024, -0.06), vec3(0.20, 0.005, 0.005), vec3(0.1, 0.7, 0.2), -1, 0.0);
	box(hit, from, dir, vec3(-0.095, -0.040, 0.06), vec3(0.025), vec3(1.0, 0.35, 0.05), WORD_FRONT, 0.007);

	const float angle = p.size.z * 6.2831853 / 6.0;
	ball(hit, from, dir, vec3(0.05 * sin(angle), -0.115, 0.05 * cos(angle)), 0.010, vec3(1.0, 0.85, 0.1));

	// What lies on the glass.
	const float t = -from.z / dir.z;
	const vec2 at = (from + t * dir).xy;
	if (t < hit.t) {
		if (inside(at - vec2(0.0, 0.055), vec2(0.045, 0.014))) {
			return centred(WORD_GLASS, at - vec2(0.0, 0.055), 0.014) ? BLACK : WHITE;
		}
		if (which_eye(at - vec2(0.0, 0.120), hit.color) || light(at, hit.color)) {
			return hit.color;
		}
	}
	return hit.color;
}

vec3
chart(vec3 from, vec3 dir)
{
	const vec2 at = (from - from.z / dir.z * dir).xy;
	vec3 paint = WHITE;

	if (light(at, paint)) {
		return paint;
	}
	if (!inside(at, vec2(0.215, 0.125))) {
		return room(from, dir, 0.15).color;
	}
	if (which_eye(at - vec2(0.165, 0.088), paint)) {
		return paint;
	}

	// A frame and a cross.
	if (!inside(at, vec2(0.213, 0.123)) ||
	    (inside(at - vec2(0.0, -0.012), vec2(0.016)) && min(abs(at.x), abs(at.y + 0.012)) < 0.0006)) {
		return BLACK;
	}

	float y = 0.096;
	for (int i = 0; i < CHART_LINES; i++) {
		if (text(CHART_FIRST + i, at - vec2(-0.203, y), CHART_HEIGHT[i])) {
			return BLACK;
		}
		y -= CHART_HEIGHT[i] * 0.6 + CHART_HEIGHT[min(i + 1, CHART_LINES - 1)];
	}

	// Lines that are 1 to 4 pixels of one eye's picture wide, upright and level.
	const float pixel = p.size.x * 2.0 / 1920.0;
	for (int i = 0; i < 4; i++) {
		const float width = pixel * float(i + 1);
		const vec2 on = at - vec2(-0.170 + 0.052 * float(i), -0.090);
		if (inside(on, vec2(0.0115, 0.020))) {
			return fract((at.x + p.size.x) / (2.0 * width)) < 0.5 ? BLACK : WHITE;
		}
		if (inside(on - vec2(0.024, 0.0), vec2(0.0115, 0.020))) {
			return fract((at.y + p.size.y) / (2.0 * width)) < 0.5 ? BLACK : WHITE;
		}
	}

	// Full steps of grey.
	const vec2 on = at - vec2(0.135, -0.090);
	if (inside(on, vec2(0.060, 0.020))) {
		return vec3(pow(floor((on.x + 0.060) / 0.015) / 7.0, 2.2) * 0.9);
	}
	return paint;
}

void
main()
{
	const vec2 pixel = vec2(dFdx(uv.x), dFdy(uv.y));
	vec3 sum = vec3(0.0);
	for (int i = 0; i < p.what.z; i++) {
		// In the middle of equal parts of the pixel, 1, 2 next to each other, or 2 by 2.
		const vec2 parts = vec2(p.what.z > 1 ? 2.0 : 1.0, p.what.z > 2 ? 2.0 : 1.0);
		const vec2 at = uv + ((vec2(i % 2, i / 2) + 0.5) / parts - 0.5) * pixel;
		const vec3 dir = vec3(mix(p.fov.x, p.fov.y, at.x), mix(p.fov.z, p.fov.w, at.y), -1.0);
		sum += p.what.x == 0 ? scene(p.eye.xyz, dir) : chart(p.eye.xyz, dir);
	}
	color = vec4(sum / float(p.what.z), 1.0);
}
