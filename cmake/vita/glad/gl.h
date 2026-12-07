#pragma once

#include <vitaGL.h>

#ifndef GL_TEXTURE_MAX_ANISOTROPY
#define GL_TEXTURE_MAX_ANISOTROPY 0x84FE
#endif
#ifndef GL_MAX_TEXTURE_MAX_ANISOTROPY
#define GL_MAX_TEXTURE_MAX_ANISOTROPY 0x84FF
#endif
#ifndef GL_TEXTURE_MAX_LEVEL
#define GL_TEXTURE_MAX_LEVEL 0x813D
#endif
#ifndef GL_CLIP_DISTANCE0
#define GL_CLIP_DISTANCE0 0x3000
#endif

typedef void* (*GLADloadfunc)(const char* name);

inline int GLAD_GL_ARB_texture_filter_anisotropic = 0;
inline int GLAD_GL_EXT_texture_filter_anisotropic = 0;

inline int gladLoadGL(GLADloadfunc)
{
    return 1;
}
