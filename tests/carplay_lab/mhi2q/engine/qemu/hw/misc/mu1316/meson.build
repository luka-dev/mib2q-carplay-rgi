opengl = dependency('appleframeworks', modules: 'OpenGL')
renderer = static_library('mu1316-renderer',
  files('backend_gl.c', 'decoder.c', 'gl2_dispatch.c', 'glpass_gpu_device_gl.c', 'server_shm.c'),
  c_args: ['-DGL_SILENCE_DEPRECATION'],
  dependencies: opengl,
)
mu1316_renderer = declare_dependency(link_with: renderer, dependencies: opengl)
