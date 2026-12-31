#!/usr/bin/env python3
# Compiles the shaders for D3D11, from the same sources as the ones for D3D9.
#
#	python make_d3d11.py			the ones of librw
#	python make_d3d11.py <directory>	all *VS.hlsl and *PS.hlsl in there, as *.inc
#
# The result is written to the directory d3d11. Needs fxc.exe from the Windows SDK,
# set FXC if it can't be found or needs something in front (e.g. "wine fxc.exe").

import os, re, shlex, struct, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

FXC = shlex.split(os.environ.get("FXC", "fxc.exe"), posix=os.name != "nt")

LIGHTS = ["DIRECTIONALS", "POINTLIGHTS", "SPOTLIGHTS"]

# name, source, defines
LIBRW = [
	("default_amb_VS", "default_VS", []),
	("default_amb_dir_VS", "default_VS", LIGHTS[:1]),
	("default_all_VS", "default_VS", LIGHTS),
	("default_PS", "default_PS", []),
	("default_tex_PS", "default_PS", ["TEX"]),
	("im2d_VS", "im2d_VS", []),
	("im2d_PS", "im2d_PS", []),
	("im2d_tex_PS", "im2d_PS", ["TEX"]),
	("matfx_env_amb_VS", "matfx_env_VS", []),
	("matfx_env_amb_dir_VS", "matfx_env_VS", LIGHTS[:1]),
	("matfx_env_all_VS", "matfx_env_VS", LIGHTS),
	("matfx_env_PS", "matfx_env_PS", []),
	("matfx_env_tex_PS", "matfx_env_PS", ["TEX"]),
	("skin_amb_VS", "skin_VS", []),
	("skin_amb_dir_VS", "skin_VS", LIGHTS[:1]),
	("skin_all_VS", "skin_VS", LIGHTS),
	("fill_VS", "fill_VS", []),
	("fill_PS", "fill_PS", []),
	("present_PS", "present_PS", []),
	("mip_PS", "mip_PS", []),
	("screen_VS", "screen_VS", []),
	("motion_VS", "motion_VS", []),
	("motionSkin_VS", "motion_VS", ["SKIN"]),
	("motion_PS", "motion_PS", []),
	("motionCamera_PS", "motionCamera_PS", []),
	("motionView_PS", "motionView_PS", []),
	("motionViewDepth_PS", "motionView_PS", ["VIEW_DEPTH"]),
	("motionViewError_PS", "motionView_PS", ["VIEW_ERROR"]),
]

# With HDR the frame buffer has values above 1.0. The usual ones limited what comes out of a shader
# before it was blended, and that's what the game was made for. So only adding light can go above 1.0,
# and shaders for the whole picture. Those have this in the source:
UNLIMITED = "// can be above 1.0"
# And this if it doesn't make colours at all
NOCOLOR = "// can be anything"

LIMIT = """
#undef main
float4 main(%s input) : SV_Target
{
	float4 color = shaderMain(input);
	return LIMIT(color);
}
"""

# D3D11 has no alpha test. The part that does it is added here,
# to a second shader because the first one is faster when it's not needed.
ALPHATEST = """
#undef main
cbuffer AlphaTest : register(b1)
{
	float4 alphaTest;	// x: reference, y: draw what is 1: not below, 0: below
};
float4 main(%s input) : SV_Target
{
	float4 color = shaderMain(input);
	color = LIMIT(color);
	if((round(color.a*255.0) >= alphaTest.x) != (alphaTest.y > 0.5))
		discard;
	return color;
}
"""

def checkTextures(name, data):
	# A sampler2D is a texture and a sampler. The code counts on both having the same number,
	# but the compiler may choose another one for the texture
	samplers, textures = [], []
	for i in range(struct.unpack_from("<I", data, 28)[0]):
		chunk = struct.unpack_from("<I", data, 32 + i*4)[0]
		if data[chunk:chunk+4] != b"SHDR":
			continue
		pos = chunk + 16
		end = chunk + 8 + struct.unpack_from("<I", data, chunk + 12)[0]*4
		while pos < end:
			token, second = struct.unpack_from("<2I", data, pos) if pos + 8 <= end else (0x0100003E, 0)
			op, size = token & 0x7FF, token >> 24 & 0x7F
			if op == 53:	# custom data
				size = second
			elif op == 88:	# dcl_resource
				textures.append(struct.unpack_from("<I", data, pos + 8)[0])
			elif op == 90:	# dcl_sampler
				samplers.append(struct.unpack_from("<I", data, pos + 8)[0])
			pos += size*4
	if samplers and sorted(samplers) != sorted(textures):
		sys.exit("%s: samplers %s but textures %s" % (name, samplers, textures))

def compile(srcdir, name, text, vertex, defines):
	with tempfile.TemporaryDirectory() as tmp:
		src = os.path.join(tmp, name + ".hlsl")
		dst = os.path.join(tmp, name + ".cso")
		with open(src, "w", newline="\n") as f:
			f.write(text)
		cmd = FXC + ["/nologo", "/T", "vs_4_0" if vertex else "ps_4_0", "/Gec", "/O3", "/Qstrip_debug",
			"/I", srcdir, "/DPOSITION=SV_Position", "/DD3D11"]
		cmd += ["/D" + d for d in defines] + ["/Fo", dst, src]
		res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
		if not os.path.exists(dst):
			sys.exit("%s: %s" % (name, res.stdout.decode(errors="replace")))
		with open(dst, "rb") as f:
			data = f.read()
		if not vertex:
			checkTextures(name, data)
		return data

def make(srcdir, outdir, name, source, defines, array, ext):
	with open(os.path.join(srcdir, source + ".hlsl")) as f:
		text = f.read()
	vertex = source.endswith("VS")
	if vertex:
		data = compile(srcdir, name, text, vertex, defines)
	else:
		argtype = re.search(r"\bmain\(\s*(\w+)", text).group(1)
		limit = "float4(max((c).rgb, 0.0), saturate((c).a))" if UNLIMITED in text else "saturate(c)"
		if NOCOLOR in text:
			limit = "(c)"
		text = "#define main shaderMain\n#define LIMIT(c) " + limit + "\n" + text
		data = compile(srcdir, name, text + LIMIT % argtype, vertex, defines)
		data += compile(srcdir, name, text + ALPHATEST % argtype, vertex, defines)
	lines = []
	for i in range(0, len(data), 16):
		lines.append("\t" + "".join("0x%02x," % b for b in data[i:i+16]) + "\n")
	with open(os.path.join(outdir, name + ext), "w", newline="\n") as f:
		f.write("// made by make_d3d11.py from " + source + ".hlsl\n")
		f.write(array % name + " = {\n" + "".join(lines) + "};\n")
	print(name, len(data))

if len(sys.argv) > 1:
	srcdir = sys.argv[1]
	names = sorted(f[:-5] for f in os.listdir(srcdir) if f.endswith(("VS.hlsl", "PS.hlsl")))
	jobs = [(n, n, [], "static unsigned char %s_cso[]", ".inc") for n in names]
else:
	srcdir = os.path.dirname(os.path.abspath(__file__))
	jobs = [(n, s, d, "const unsigned char g_%s20_main[]" % n[-2:].lower() + "%.0s", ".h") for n, s, d in LIBRW]
outdir = os.path.join(srcdir, "d3d11")
os.makedirs(outdir, exist_ok=True)
with ThreadPoolExecutor(os.cpu_count()) as pool:
	for job in [pool.submit(make, srcdir, outdir, *j) for j in jobs]:
		job.result()
