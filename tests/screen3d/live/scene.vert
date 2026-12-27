// Copyright 2026, Oriel contributors.
// SPDX-License-Identifier: BSL-1.0
#version 450

layout(location = 0) out vec2 uv; // 0 to 1 from the left and from the top

void
main()
{
	uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
