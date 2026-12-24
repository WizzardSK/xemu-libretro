specific_ss.add(files(
	'cost.c',
	'pgraph.c',
	'profile.c',
	'stages.c',
	'rdi.c',
	'seed.c',
	's3tc.c',
	'swizzle.c',
	'texture.c',
	'vertex.c',
	'writeback.c',
	))
if have_renderdoc
	specific_ss.add(files('debug_renderdoc.c'))
endif
subdir('thirdparty')
subdir('null')
if host_os == 'android'
	# Vulkan only, through the frontend's context
	subdir('glsl')
	subdir('vk')
else
	subdir('gl')
	subdir('glsl')
	subdir('vk')
endif
specific_ss.add(nv2a_vsh_cpu)
