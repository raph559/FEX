/*
$info$
tags: thunklibs|GL
desc: Uses glXGetProcAddress instead of dlsym
$end_info$
*/

#include <cstdio>
#include <cstdlib>
#include <string_view>

#define GL_GLEXT_PROTOTYPES 1
#define GLX_GLXEXT_PROTOTYPES 1

#include "glcorearb.h"

#include <GL/glx.h>
#include <GL/glxext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <xcb/xcb.h>

#define FEX_THUNK_NO_AUTO_VOID_PTR_TRANSLATE
#include "common/Host.h"

template<> inline constexpr bool fex_is_opaque_handle_ptr<_XDisplay> = true;
template<> inline constexpr bool fex_is_opaque_handle_ptr<xcb_connection_t> = true;
template<> inline constexpr bool fex_is_opaque_handle_ptr<__GLXcontextRec> = true;
template<> inline constexpr bool fex_is_opaque_handle_ptr<__GLXFBConfigRec> = true;
template<> inline constexpr bool fex_is_opaque_handle_ptr<__GLsync> = true;
#ifdef IS_32BIT_THUNK
template<> inline constexpr bool fex_is_32bit_boxed_handle<__GLXcontextRec> = true;
template<> inline constexpr bool fex_is_32bit_boxed_handle<__GLXFBConfigRec> = true;
template<> inline constexpr bool fex_is_32bit_boxed_handle<__GLsync> = true;
#endif
#include "common/X11Manager.h"

template<>
struct host_layout<_XDisplay*> {
  _XDisplay* data;
  _XDisplay* guest_display;

  host_layout(guest_layout<_XDisplay*>&);

  ~host_layout();
};

static X11Manager x11_manager;

static void* (*GuestMalloc)(guest_size_t) = nullptr;
static void (*GuestFree)(void*) = nullptr;

host_layout<_XDisplay*>::host_layout(guest_layout<_XDisplay*>& guest)
  : guest_display(guest.force_get_host_pointer()) {
  data = x11_manager.GuestToHostDisplay(guest_display);
}

host_layout<_XDisplay*>::~host_layout() {
  // Flush host-side event queue to make effects of the guest-side connection visible
  x11_manager.HostXFlush(data);
}

// Functions returning _XDisplay* should be handled explicitly via ptr_passthrough
guest_layout<_XDisplay*> to_guest(host_layout<_XDisplay*>) = delete;

static void fexfn_impl_libGL_GL_SetGuestMalloc(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &GuestMalloc);
}

static void fexfn_impl_libGL_GL_SetGuestFree(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &GuestFree);
}

static void fexfn_impl_libGL_GL_SetGuestXGetVisualInfo(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &x11_manager.GuestXGetVisualInfo);
}

static void fexfn_impl_libGL_GL_SetGuestXSync(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &x11_manager.GuestXSync);
}

static void fexfn_impl_libGL_GL_SetGuestXDisplayString(uintptr_t GuestTarget, uintptr_t GuestUnpacker) {
  MakeHostTrampolineForGuestFunctionAt(GuestTarget, GuestUnpacker, &x11_manager.GuestXDisplayString);
}

#include "thunkgen_host_libGL.inl"


#include <atomic>
#ifdef IS_32BIT_THUNK
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#endif

#ifndef GL_DRAW_INDIRECT_BUFFER_BINDING
#define GL_DRAW_INDIRECT_BUFFER_BINDING 0x8F43
#endif
#ifndef GL_DISPATCH_INDIRECT_BUFFER
#define GL_DISPATCH_INDIRECT_BUFFER 0x90EE
#endif
#ifndef GL_DISPATCH_INDIRECT_BUFFER_BINDING
#define GL_DISPATCH_INDIRECT_BUFFER_BINDING 0x90EF
#endif
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
#ifndef GL_SHADER_STORAGE_BUFFER_BINDING
#define GL_SHADER_STORAGE_BUFFER_BINDING 0x90D3
#endif
#ifndef GL_ATOMIC_COUNTER_BUFFER
#define GL_ATOMIC_COUNTER_BUFFER 0x92C0
#endif
#ifndef GL_ATOMIC_COUNTER_BUFFER_BINDING
#define GL_ATOMIC_COUNTER_BUFFER_BINDING 0x92C1
#endif
#ifndef GL_QUERY_BUFFER
#define GL_QUERY_BUFFER 0x9192
#endif
#ifndef GL_QUERY_BUFFER_BINDING
#define GL_QUERY_BUFFER_BINDING 0x9193
#endif
#ifndef GL_PARAMETER_BUFFER
#define GL_PARAMETER_BUFFER 0x80EE
#endif
#ifndef GL_PARAMETER_BUFFER_BINDING
#define GL_PARAMETER_BUFFER_BINDING 0x80EF
#endif
#ifndef GL_MAP_PERSISTENT_BIT
#define GL_MAP_PERSISTENT_BIT 0x0040
#endif

namespace gl_low4g {

static inline const void* buf_ptr(const void* p, GLenum binding_pname) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p);
  if (!fex_is_low_addr(a) || !fex_low_mem_base()) return p;
  GLint bound = 0;
  fexldr_ptr_libGL_glGetIntegerv(binding_pname, &bound);
  return bound ? p : reinterpret_cast<const void*>(a + fex_low_mem_base());
}

static inline void* buf_ptr_mut(void* p, GLenum binding_pname) {
  return const_cast<void*>(buf_ptr(p, binding_pname));
}

#define GL_LOW4G_WRAP(name, ret, params, call_args) \
  static std::atomic<fexldr_type_libGL_##name*> s_real_##name {nullptr}; \
  static ret wrap_##name params { \
    return s_real_##name.load(std::memory_order_acquire) call_args; \
  } \
  static void (*reg_##name(void (*real_fn)()))() { \
    s_real_##name.store(reinterpret_cast<fexldr_type_libGL_##name*>(real_fn), std::memory_order_release); \
    return reinterpret_cast<void (*)()>(&wrap_##name); \
  }

// A wrapper that first runs `before` (its parameters are in scope).
#define GL_LOW4G_WRAP_BEFORE(name, ret, params, call_args, before) \
  static std::atomic<fexldr_type_libGL_##name*> s_real_##name {nullptr}; \
  static ret wrap_##name params { \
    before; \
    return s_real_##name.load(std::memory_order_acquire) call_args; \
  } \
  static void (*reg_##name(void (*real_fn)()))() { \
    s_real_##name.store(reinterpret_cast<fexldr_type_libGL_##name*>(real_fn), std::memory_order_release); \
    return reinterpret_cast<void (*)()>(&wrap_##name); \
  }

// A buffer given new data store (glBufferData) is unmapped if it was mapped: a 32-bit program's shadow of its mapping
// goes back to the program's heap (below 4 GiB), which would otherwise keep it for good.
#ifdef IS_32BIT_THUNK
static void shadow_drop_target(GLenum target);
static void shadow_drop_buffer(GLuint buffer);
#else
static inline void shadow_drop_target(GLenum) {}
static inline void shadow_drop_buffer(GLuint) {}
#endif

// Unconditional data pointers
GL_LOW4G_WRAP_BEFORE(glBufferData, void, (GLenum t, GLsizeiptr s, const void* d, GLenum u), (t, s, fex_low_to_host_ptr(d), u),
                     shadow_drop_target(t))
GL_LOW4G_WRAP_BEFORE(glBufferDataARB, void, (GLenum t, GLsizeiptrARB s, const void* d, GLenum u),
                     (t, s, fex_low_to_host_ptr(d), u), shadow_drop_target(t))
GL_LOW4G_WRAP(glBufferSubData, void, (GLenum t, GLintptr o, GLsizeiptr s, const void* d), (t, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glBufferSubDataARB, void, (GLenum t, GLintptrARB o, GLsizeiptrARB s, const void* d), (t, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glGetBufferSubData, void, (GLenum t, GLintptr o, GLsizeiptr s, void* d), (t, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glGetBufferSubDataARB, void, (GLenum t, GLintptrARB o, GLsizeiptrARB s, void* d), (t, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP_BEFORE(glNamedBufferData, void, (GLuint b, GLsizeiptr s, const void* d, GLenum u),
                     (b, s, fex_low_to_host_ptr(d), u), shadow_drop_buffer(b))
GL_LOW4G_WRAP_BEFORE(glNamedBufferDataEXT, void, (GLuint b, GLsizeiptr s, const void* d, GLenum u),
                     (b, s, fex_low_to_host_ptr(d), u), shadow_drop_buffer(b))
GL_LOW4G_WRAP(glNamedBufferSubData, void, (GLuint b, GLintptr o, GLsizeiptr s, const void* d), (b, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glNamedBufferSubDataEXT, void, (GLuint b, GLintptr o, GLsizeiptr s, const void* d), (b, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glGetNamedBufferSubData, void, (GLuint b, GLintptr o, GLsizeiptr s, void* d), (b, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glGetNamedBufferSubDataEXT, void, (GLuint b, GLintptr o, GLsizeiptr s, void* d), (b, o, s, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glBufferStorage, void, (GLenum t, GLsizeiptr s, const void* d, GLbitfield f), (t, s, fex_low_to_host_ptr(d), f))
GL_LOW4G_WRAP(glNamedBufferStorage, void, (GLuint b, GLsizeiptr s, const void* d, GLbitfield f), (b, s, fex_low_to_host_ptr(d), f))
GL_LOW4G_WRAP(glNamedBufferStorageEXT, void, (GLuint b, GLsizeiptr s, const void* d, GLbitfield f), (b, s, fex_low_to_host_ptr(d), f))
GL_LOW4G_WRAP(glClearBufferData, void, (GLenum t, GLenum i, GLenum f, GLenum ty, const void* d), (t, i, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearBufferSubData, void, (GLenum t, GLenum i, GLintptr o, GLsizeiptr s, GLenum f, GLenum ty, const void* d), (t, i, o, s, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearNamedBufferData, void, (GLuint b, GLenum i, GLenum f, GLenum ty, const void* d), (b, i, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearNamedBufferDataEXT, void, (GLuint b, GLenum i, GLenum f, GLenum ty, const void* d), (b, i, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearNamedBufferSubData, void, (GLuint b, GLenum i, GLintptr o, GLsizeiptr s, GLenum f, GLenum ty, const void* d), (b, i, o, s, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearNamedBufferSubDataEXT, void, (GLuint b, GLenum i, GLsizeiptr o, GLsizeiptr s, GLenum f, GLenum ty, const void* d), (b, i, o, s, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearTexImage, void, (GLuint tx, GLint l, GLenum f, GLenum ty, const void* d), (tx, l, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glClearTexSubImage, void, (GLuint tx, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei dp, GLenum f, GLenum ty, const void* d), (tx, l, x, y, z, w, h, dp, f, ty, fex_low_to_host_ptr(d)))
GL_LOW4G_WRAP(glProgramBinary, void, (GLuint p, GLenum bf, const void* b, GLsizei l), (p, bf, fex_low_to_host_ptr(b), l))
GL_LOW4G_WRAP(glGetProgramBinary, void, (GLuint p, GLsizei bs, GLsizei* l, GLenum* bf, void* b), (p, bs, l, bf, fex_low_to_host_ptr(b)))
GL_LOW4G_WRAP(glShaderBinary, void, (GLsizei c, const GLuint* sh, GLenum bf, const void* b, GLsizei l), (c, sh, bf, fex_low_to_host_ptr(b), l))
GL_LOW4G_WRAP(glProgramStringARB, void, (GLenum t, GLenum f, GLsizei l, const void* s), (t, f, l, fex_low_to_host_ptr(s)))
GL_LOW4G_WRAP(glGetProgramStringARB, void, (GLenum t, GLenum p, void* s), (t, p, fex_low_to_host_ptr(s)))
GL_LOW4G_WRAP(glNamedProgramStringEXT, void, (GLuint pr, GLenum t, GLenum f, GLsizei l, const void* s), (pr, t, f, l, fex_low_to_host_ptr(s)))
GL_LOW4G_WRAP(glGetNamedProgramStringEXT, void, (GLuint pr, GLenum t, GLenum p, void* s), (pr, t, p, fex_low_to_host_ptr(s)))
GL_LOW4G_WRAP(glCallLists, void, (GLsizei n, GLenum ty, const void* l), (n, ty, fex_low_to_host_ptr(l)))

// Pixel UNPACK buffer pointers
GL_LOW4G_WRAP(glTexImage1D, void, (GLenum t, GLint l, GLint i, GLsizei w, GLint b, GLenum f, GLenum ty, const void* p), (t, l, i, w, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexImage2D, void, (GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void* p), (t, l, i, w, h, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexImage3D, void, (GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum f, GLenum ty, const void* p), (t, l, i, w, h, d, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexImage3DEXT, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum f, GLenum ty, const void* p), (t, l, i, w, h, d, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage1D, void, (GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLenum ty, const void* p), (t, l, x, w, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage1DEXT, void, (GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLenum ty, const void* p), (t, l, x, w, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage2D, void, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p), (t, l, x, y, w, h, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage2DEXT, void, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p), (t, l, x, y, w, h, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage3D, void, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* p), (t, l, x, y, z, w, h, d, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexSubImage3DEXT, void, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* p), (t, l, x, y, z, w, h, d, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage1D, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLint b, GLsizei s, const void* p), (t, l, i, w, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage1DARB, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLint b, GLsizei s, const void* p), (t, l, i, w, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage2D, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLint b, GLsizei s, const void* p), (t, l, i, w, h, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage2DARB, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLint b, GLsizei s, const void* p), (t, l, i, w, h, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage3D, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLsizei s, const void* p), (t, l, i, w, h, d, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexImage3DARB, void, (GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLsizei s, const void* p), (t, l, i, w, h, d, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage1D, void, (GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLsizei s, const void* p), (t, l, x, w, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage1DARB, void, (GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLsizei s, const void* p), (t, l, x, w, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage2D, void, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei s, const void* p), (t, l, x, y, w, h, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage2DARB, void, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei s, const void* p), (t, l, x, y, w, h, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage3D, void, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLsizei s, const void* p), (t, l, x, y, z, w, h, d, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTexSubImage3DARB, void, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLsizei s, const void* p), (t, l, x, y, z, w, h, d, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureSubImage1D, void, (GLuint tx, GLint l, GLint x, GLsizei w, GLenum f, GLenum ty, const void* p), (tx, l, x, w, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureSubImage2D, void, (GLuint tx, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p), (tx, l, x, y, w, h, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureSubImage3D, void, (GLuint tx, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* p), (tx, l, x, y, z, w, h, d, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureImage1DEXT, void, (GLuint tx, GLenum t, GLint l, GLint i, GLsizei w, GLint b, GLenum f, GLenum ty, const void* p), (tx, t, l, i, w, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureImage2DEXT, void, (GLuint tx, GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty, const void* p), (tx, t, l, i, w, h, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureImage3DEXT, void, (GLuint tx, GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum f, GLenum ty, const void* p), (tx, t, l, i, w, h, d, b, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureSubImage1DEXT, void, (GLuint tx, GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLenum ty, const void* p), (tx, t, l, x, w, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureSubImage2DEXT, void, (GLuint tx, GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p), (tx, t, l, x, y, w, h, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTextureSubImage3DEXT, void, (GLuint tx, GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* p), (tx, t, l, x, y, z, w, h, d, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureSubImage1D, void, (GLuint tx, GLint l, GLint x, GLsizei w, GLenum f, GLsizei s, const void* p), (tx, l, x, w, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureSubImage2D, void, (GLuint tx, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei s, const void* p), (tx, l, x, y, w, h, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureSubImage3D, void, (GLuint tx, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLsizei s, const void* p), (tx, l, x, y, z, w, h, d, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureImage1DEXT, void, (GLuint tx, GLenum t, GLint l, GLenum i, GLsizei w, GLint b, GLsizei s, const void* p), (tx, t, l, i, w, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureImage2DEXT, void, (GLuint tx, GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLint b, GLsizei s, const void* p), (tx, t, l, i, w, h, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureImage3DEXT, void, (GLuint tx, GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLsizei s, const void* p), (tx, t, l, i, w, h, d, b, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureSubImage1DEXT, void, (GLuint tx, GLenum t, GLint l, GLint x, GLsizei w, GLenum f, GLsizei s, const void* p), (tx, t, l, x, w, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureSubImage2DEXT, void, (GLuint tx, GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei s, const void* p), (tx, t, l, x, y, w, h, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glCompressedTextureSubImage3DEXT, void, (GLuint tx, GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLsizei s, const void* p), (tx, t, l, x, y, z, w, h, d, f, s, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawPixels, void, (GLsizei w, GLsizei h, GLenum f, GLenum ty, const void* p), (w, h, f, ty, buf_ptr(p, GL_PIXEL_UNPACK_BUFFER_BINDING)))

// Pixel PACK buffer pointers
GL_LOW4G_WRAP(glReadPixels, void, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, void* p), (x, y, w, h, f, ty, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glReadnPixels, void, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, GLsizei bs, void* p), (x, y, w, h, f, ty, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glReadnPixelsARB, void, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, GLsizei bs, void* p), (x, y, w, h, f, ty, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetTexImage, void, (GLenum t, GLint l, GLenum f, GLenum ty, void* p), (t, l, f, ty, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetnTexImage, void, (GLenum t, GLint l, GLenum f, GLenum ty, GLsizei bs, void* p), (t, l, f, ty, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetnTexImageARB, void, (GLenum t, GLint l, GLenum f, GLenum ty, GLsizei bs, void* p), (t, l, f, ty, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetCompressedTexImage, void, (GLenum t, GLint l, void* p), (t, l, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetCompressedTexImageARB, void, (GLenum t, GLint l, void* p), (t, l, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetnCompressedTexImage, void, (GLenum t, GLint l, GLsizei bs, void* p), (t, l, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetnCompressedTexImageARB, void, (GLenum t, GLint l, GLsizei bs, void* p), (t, l, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetTextureImage, void, (GLuint tx, GLint l, GLenum f, GLenum ty, GLsizei bs, void* p), (tx, l, f, ty, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetTextureImageEXT, void, (GLuint tx, GLenum t, GLint l, GLenum f, GLenum ty, void* p), (tx, t, l, f, ty, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetTextureSubImage, void, (GLuint tx, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, GLsizei bs, void* p), (tx, l, x, y, z, w, h, d, f, ty, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetCompressedTextureImage, void, (GLuint tx, GLint l, GLsizei bs, void* p), (tx, l, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetCompressedTextureImageEXT, void, (GLuint tx, GLenum t, GLint l, void* p), (tx, t, l, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))
GL_LOW4G_WRAP(glGetCompressedTextureSubImage, void, (GLuint tx, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLsizei bs, void* p), (tx, l, x, y, z, w, h, d, bs, buf_ptr_mut(p, GL_PIXEL_PACK_BUFFER_BINDING)))

// Vertex ARRAY buffer pointers
GL_LOW4G_WRAP(glVertexAttribPointer, void, (GLuint i, GLint s, GLenum ty, GLboolean n, GLsizei st, const void* p), (i, s, ty, n, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribPointerARB, void, (GLuint i, GLint s, GLenum ty, GLboolean n, GLsizei st, const void* p), (i, s, ty, n, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribIPointer, void, (GLuint i, GLint s, GLenum ty, GLsizei st, const void* p), (i, s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribIPointerEXT, void, (GLuint i, GLint s, GLenum ty, GLsizei st, const void* p), (i, s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribLPointer, void, (GLuint i, GLint s, GLenum ty, GLsizei st, const void* p), (i, s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexAttribLPointerEXT, void, (GLuint i, GLint s, GLenum ty, GLsizei st, const void* p), (i, s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glVertexPointer, void, (GLint s, GLenum ty, GLsizei st, const void* p), (s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glNormalPointer, void, (GLenum ty, GLsizei st, const void* p), (ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glColorPointer, void, (GLint s, GLenum ty, GLsizei st, const void* p), (s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glTexCoordPointer, void, (GLint s, GLenum ty, GLsizei st, const void* p), (s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glIndexPointer, void, (GLenum ty, GLsizei st, const void* p), (ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glEdgeFlagPointer, void, (GLsizei st, const void* p), (st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glSecondaryColorPointer, void, (GLint s, GLenum ty, GLsizei st, const void* p), (s, ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glFogCoordPointer, void, (GLenum ty, GLsizei st, const void* p), (ty, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glInterleavedArrays, void, (GLenum f, GLsizei st, const void* p), (f, st, buf_ptr(p, GL_ARRAY_BUFFER_BINDING)))

// Element ARRAY buffer pointers
GL_LOW4G_WRAP(glDrawElements, void, (GLenum m, GLsizei c, GLenum ty, const void* p), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawElementsInstanced, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic))
GL_LOW4G_WRAP(glDrawElementsInstancedARB, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic))
GL_LOW4G_WRAP(glDrawElementsInstancedEXT, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic))
GL_LOW4G_WRAP(glDrawElementsBaseVertex, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLint bv), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), bv))
GL_LOW4G_WRAP(glDrawElementsInstancedBaseVertex, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic, GLint bv), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic, bv))
GL_LOW4G_WRAP(glDrawElementsInstancedBaseInstance, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic, GLuint bi), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic, bi))
GL_LOW4G_WRAP(glDrawElementsInstancedBaseVertexBaseInstance, void, (GLenum m, GLsizei c, GLenum ty, const void* p, GLsizei ic, GLint bv, GLuint bi), (m, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), ic, bv, bi))
GL_LOW4G_WRAP(glDrawRangeElements, void, (GLenum m, GLuint s, GLuint e, GLsizei c, GLenum ty, const void* p), (m, s, e, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawRangeElementsEXT, void, (GLenum m, GLuint s, GLuint e, GLsizei c, GLenum ty, const void* p), (m, s, e, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawRangeElementsBaseVertex, void, (GLenum m, GLuint s, GLuint e, GLsizei c, GLenum ty, const void* p, GLint bv), (m, s, e, c, ty, buf_ptr(p, GL_ELEMENT_ARRAY_BUFFER_BINDING), bv))

// Draw INDIRECT buffer pointers
GL_LOW4G_WRAP(glDrawArraysIndirect, void, (GLenum m, const void* p), (m, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING)))
GL_LOW4G_WRAP(glDrawElementsIndirect, void, (GLenum m, GLenum ty, const void* p), (m, ty, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING)))
GL_LOW4G_WRAP(glMultiDrawArraysIndirect, void, (GLenum m, const void* p, GLsizei dc, GLsizei st), (m, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING), dc, st))
GL_LOW4G_WRAP(glMultiDrawElementsIndirect, void, (GLenum m, GLenum ty, const void* p, GLsizei dc, GLsizei st), (m, ty, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING), dc, st))
GL_LOW4G_WRAP(glMultiDrawArraysIndirectCount, void, (GLenum m, const void* p, GLintptr dp, GLsizei mdc, GLsizei st), (m, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING), dp, mdc, st))
GL_LOW4G_WRAP(glMultiDrawArraysIndirectCountARB, void, (GLenum m, const void* p, GLintptr dp, GLsizei mdc, GLsizei st), (m, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING), dp, mdc, st))
GL_LOW4G_WRAP(glMultiDrawElementsIndirectCount, void, (GLenum m, GLenum ty, const void* p, GLintptr dp, GLsizei mdc, GLsizei st), (m, ty, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING), dp, mdc, st))
GL_LOW4G_WRAP(glMultiDrawElementsIndirectCountARB, void, (GLenum m, GLenum ty, const void* p, GLintptr dp, GLsizei mdc, GLsizei st), (m, ty, buf_ptr(p, GL_DRAW_INDIRECT_BUFFER_BINDING), dp, mdc, st))

#ifdef IS_32BIT_THUNK
// -------------------------------------------------------------------------
// 32-bit guest host-pointer bridging (strings, mapped buffers, handle GC)
// -------------------------------------------------------------------------
static std::mutex s_str_mu;
static std::unordered_map<std::string, uint32_t> s_str_cache;

static const char* dup_host_string_to_guest32(const char* host_str) {
  if (!host_str) {
    return nullptr;
  }
  if (fex_host_ptr_in_guest32(reinterpret_cast<uintptr_t>(host_str))) {
    return host_str;
  }
  if (!GuestMalloc) {
    return host_str;
  }
  std::string key(host_str);
  {
    std::lock_guard lk(s_str_mu);
    auto it = s_str_cache.find(key);
    if (it != s_str_cache.end()) {
      return reinterpret_cast<const char*>(static_cast<uintptr_t>(it->second));
    }
  }
  size_t len = key.size();
  void* gptr = GuestMalloc(static_cast<guest_size_t>(len + 1));
  if (!gptr) {
    return nullptr;
  }
  uint32_t gaddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(gptr));
  memcpy(reinterpret_cast<void*>(fex_low_to_host_addr(gaddr)), key.data(), len + 1);
  uint32_t existing = 0;
  {
    std::lock_guard lk(s_str_mu);
    auto [it, inserted] = s_str_cache.emplace(std::move(key), gaddr);
    if (!inserted) {
      existing = it->second;
    }
  }
  if (existing) {
    if (GuestFree) {
      GuestFree(gptr);
    }
    return reinterpret_cast<const char*>(static_cast<uintptr_t>(existing));
  }
  return reinterpret_cast<const char*>(static_cast<uintptr_t>(gaddr));
}

static const GLubyte* dup_host_ubyte_string_to_guest32(const GLubyte* s) {
  return reinterpret_cast<const GLubyte*>(dup_host_string_to_guest32(reinterpret_cast<const char*>(s)));
}

#undef GL_LOW4G_WRAP

#define GL_LOW4G_WRAP_STR_UB(name, params, call_args) \
  static std::atomic<fexldr_type_libGL_##name*> s_real_##name {nullptr}; \
  static const GLubyte* wrap_##name params { \
    return dup_host_ubyte_string_to_guest32(s_real_##name.load(std::memory_order_acquire) call_args); \
  } \
  static void (*reg_##name(void (*real_fn)()))() { \
    s_real_##name.store(reinterpret_cast<fexldr_type_libGL_##name*>(real_fn), std::memory_order_release); \
    return reinterpret_cast<void (*)()>(&wrap_##name); \
  }

#define GL_LOW4G_WRAP_STR_CH(name, params, call_args) \
  static std::atomic<fexldr_type_libGL_##name*> s_real_##name {nullptr}; \
  static const char* wrap_##name params { \
    return dup_host_string_to_guest32(s_real_##name.load(std::memory_order_acquire) call_args); \
  } \
  static void (*reg_##name(void (*real_fn)()))() { \
    s_real_##name.store(reinterpret_cast<fexldr_type_libGL_##name*>(real_fn), std::memory_order_release); \
    return reinterpret_cast<void (*)()>(&wrap_##name); \
  }

// Note: glGetString was declared above by mistake if not guarded; redefine cleanly without duplicate!
#endif
#ifdef IS_32BIT_THUNK
GL_LOW4G_WRAP_STR_UB(glGetString, (GLenum name), (name))
GL_LOW4G_WRAP_STR_UB(glGetStringi, (GLenum name, GLuint index), (name, index))
GL_LOW4G_WRAP_STR_CH(glXGetClientString, (Display* dpy, int name), (dpy, name))
GL_LOW4G_WRAP_STR_CH(glXQueryExtensionsString, (Display* dpy, int screen), (dpy, screen))
GL_LOW4G_WRAP_STR_CH(glXQueryServerString, (Display* dpy, int screen, int name), (dpy, screen, name))
GL_LOW4G_WRAP_STR_CH(glXQueryCurrentRendererStringMESA, (int attribute), (attribute))
GL_LOW4G_WRAP_STR_CH(glXQueryRendererStringMESA, (Display* dpy, int screen, int renderer, int attribute), (dpy, screen, renderer, attribute))
#undef GL_LOW4G_WRAP_STR_UB
#undef GL_LOW4G_WRAP_STR_CH

// Shadow-buffer bridge for 32-bit glMapBuffer* / glFlushMappedBufferRange* / glUnmapBuffer*
struct MappedShadow32 {
  void* ctx;
  GLuint buffer;
  void* host_ptr;
  uint32_t guest_ptr;
  size_t length;
  bool writable;
  bool flush_explicit;
  bool persistent;
};

static std::mutex s_map_mu;
static std::vector<MappedShadow32> s_maps;
static std::atomic<uint32_t> s_persistent_maps {0};

static GLenum target_to_binding_pname(GLenum target) {
  switch (target) {
  case GL_ARRAY_BUFFER: return GL_ARRAY_BUFFER_BINDING;
  case GL_ELEMENT_ARRAY_BUFFER: return GL_ELEMENT_ARRAY_BUFFER_BINDING;
  case GL_PIXEL_PACK_BUFFER: return GL_PIXEL_PACK_BUFFER_BINDING;
  case GL_PIXEL_UNPACK_BUFFER: return GL_PIXEL_UNPACK_BUFFER_BINDING;
  case GL_UNIFORM_BUFFER: return GL_UNIFORM_BUFFER_BINDING;
  case GL_TEXTURE_BUFFER: return GL_TEXTURE_BUFFER_BINDING;
  case GL_TRANSFORM_FEEDBACK_BUFFER: return GL_TRANSFORM_FEEDBACK_BUFFER_BINDING;
  case GL_COPY_READ_BUFFER: return GL_COPY_READ_BUFFER_BINDING;
  case GL_COPY_WRITE_BUFFER: return GL_COPY_WRITE_BUFFER_BINDING;
  case GL_DRAW_INDIRECT_BUFFER: return GL_DRAW_INDIRECT_BUFFER_BINDING;
  case GL_SHADER_STORAGE_BUFFER: return GL_SHADER_STORAGE_BUFFER_BINDING;
  case GL_DISPATCH_INDIRECT_BUFFER: return GL_DISPATCH_INDIRECT_BUFFER_BINDING;
  case GL_ATOMIC_COUNTER_BUFFER: return GL_ATOMIC_COUNTER_BUFFER_BINDING;
  case GL_QUERY_BUFFER: return GL_QUERY_BUFFER_BINDING;
  case GL_PARAMETER_BUFFER: return GL_PARAMETER_BUFFER_BINDING;
  default: return 0;
  }
}

static GLuint get_bound_buffer_id(GLenum target) {
  GLenum pname = target_to_binding_pname(target);
  if (!pname || !fexldr_ptr_libGL_glGetIntegerv) {
    return 0;
  }
  GLint id = 0;
  fexldr_ptr_libGL_glGetIntegerv(pname, &id);
  return static_cast<GLuint>(id);
}

static void* get_current_glx_ctx() {
  return fexldr_ptr_libGL_glXGetCurrentContext ? reinterpret_cast<void*>(fexldr_ptr_libGL_glXGetCurrentContext()) : nullptr;
}

static void shadow_report_no_room(GLuint buffer, size_t bytes);

static void* shadow_register_map(GLuint buffer, void* host_ptr, size_t length, bool readable, bool writable, bool flush_explicit, bool persistent) {
  if (!host_ptr) {
    return nullptr;
  }
  if (fex_host_ptr_in_guest32(reinterpret_cast<uintptr_t>(host_ptr))) {
    return host_ptr;
  }
  if (!GuestMalloc) {
    return host_ptr;
  }
  size_t alloc_size = length > 0 ? length : 1;
  void* gptr = GuestMalloc(static_cast<guest_size_t>(alloc_size));
  if (!gptr) {
    shadow_report_no_room(buffer, alloc_size);
    return nullptr;
  }
  uint32_t gaddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(gptr));
  if (readable && length > 0) {
    memcpy(reinterpret_cast<void*>(fex_low_to_host_addr(gaddr)), host_ptr, length);
  }
  void* ctx = get_current_glx_ctx();
  uint32_t stale = 0;
  {
    std::lock_guard lk(s_map_mu);
    // Remove any stale entry for the same (ctx, buffer): its buffer was unmapped without us (deleted or given new data
    // store while mapped); its shadow goes back to the program's heap below.
    for (auto it = s_maps.begin(); it != s_maps.end(); ++it) {
      if (it->ctx == ctx && it->buffer == buffer) {
        if (it->persistent) {
          s_persistent_maps.fetch_sub(1, std::memory_order_relaxed);
        }
        stale = it->guest_ptr;
        s_maps.erase(it);
        break;
      }
    }
    s_maps.push_back(MappedShadow32 {
      .ctx = ctx,
      .buffer = buffer,
      .host_ptr = host_ptr,
      .guest_ptr = gaddr,
      .length = length,
      .writable = writable,
      .flush_explicit = flush_explicit,
      .persistent = persistent,
    });
    if (persistent) {
      s_persistent_maps.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (stale && GuestFree) {
    GuestFree(reinterpret_cast<void*>(static_cast<uintptr_t>(stale)));
  }
  return reinterpret_cast<void*>(static_cast<uintptr_t>(gaddr));
}

// The shadows of `buffer` mapped in the current context, taken out: the buffer was unmapped without glUnmapBuffer
// (deleted, or given new data store). Each goes back to the program's heap.
static void shadow_drop_buffer(GLuint buffer) {
  if (!buffer || !GuestFree) {
    return;
  }
  void* ctx = get_current_glx_ctx();
  std::vector<uint32_t> freed;
  {
    std::lock_guard lk(s_map_mu);
    for (auto it = s_maps.begin(); it != s_maps.end();) {
      if (it->ctx == ctx && it->buffer == buffer) {
        if (it->persistent) {
          s_persistent_maps.fetch_sub(1, std::memory_order_relaxed);
        }
        freed.push_back(it->guest_ptr);
        it = s_maps.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (uint32_t p : freed) {
    GuestFree(reinterpret_cast<void*>(static_cast<uintptr_t>(p)));
  }
}

// As shadow_drop_buffer, for the buffer bound to `target`: asked only while the context has a shadow at all.
static void shadow_drop_target(GLenum target) {
  void* ctx = get_current_glx_ctx();
  {
    std::lock_guard lk(s_map_mu);
    bool any = false;
    for (const auto& m : s_maps) {
      any |= m.ctx == ctx;
    }
    if (!any) {
      return;
    }
  }
  shadow_drop_buffer(get_bound_buffer_id(target));
}

// A shadow that found no room in the program's heap: the program then sees glMapBuffer fail. The first three, then
// one in 256, with the shadows held then.
static void shadow_report_no_room(GLuint buffer, size_t bytes) {
  static std::atomic<uint32_t> told {0};
  uint32_t n = told.fetch_add(1, std::memory_order_relaxed);
  if (n >= 3 && n % 256) {
    return;
  }
  size_t count = 0, held = 0;
  {
    std::lock_guard lk(s_map_mu);
    for (const auto& m : s_maps) {
      count++;
      held += m.length;
    }
  }
  fprintf(stderr, "32-bit GL: no room in the program's heap for a %zu KiB shadow of buffer %u (refusal %u); %zu shadows "
                  "of mapped buffers hold %zu KiB\n", bytes >> 10, buffer, n + 1, count, held >> 10);
}

static void shadow_flush_range(GLuint buffer, GLintptr offset, GLsizeiptr length) {
  if (length <= 0 || offset < 0) {
    return;
  }
  void* ctx = get_current_glx_ctx();
  void* host_ptr = nullptr;
  uint32_t guest_ptr = 0;
  size_t map_len = 0;
  {
    std::lock_guard lk(s_map_mu);
    auto match = s_maps.end();
    for (auto it = s_maps.begin(); it != s_maps.end(); ++it) {
      if (it->buffer == buffer) {
        if (it->ctx == ctx) {
          match = it;
          break;
        }
        if (match == s_maps.end()) {
          match = it;
        }
      }
    }
    if (match != s_maps.end()) {
      host_ptr = match->host_ptr;
      guest_ptr = match->guest_ptr;
      map_len = match->length;
    }
  }
  if (host_ptr && guest_ptr && static_cast<size_t>(offset) < map_len) {
    size_t copy_len = std::min(static_cast<size_t>(length), map_len - static_cast<size_t>(offset));
    memcpy(static_cast<uint8_t*>(host_ptr) + offset,
           reinterpret_cast<const uint8_t*>(fex_low_to_host_addr(guest_ptr)) + offset, copy_len);
  }
}

static void shadow_flush_persistent() {
  if (s_persistent_maps.load(std::memory_order_relaxed) == 0) {
    return;
  }
  std::lock_guard lk(s_map_mu);
  for (const auto& m : s_maps) {
    if (m.persistent && m.writable && !m.flush_explicit && m.length > 0) {
      memcpy(m.host_ptr, reinterpret_cast<const void*>(fex_low_to_host_addr(m.guest_ptr)), m.length);
    }
  }
}

static bool shadow_take_for_unmap(GLuint buffer, MappedShadow32& out) {
  void* ctx = get_current_glx_ctx();
  std::lock_guard lk(s_map_mu);
  auto match = s_maps.end();
  for (auto it = s_maps.begin(); it != s_maps.end(); ++it) {
    if (it->buffer == buffer) {
      if (it->ctx == ctx) {
        match = it;
        break;
      }
      if (match == s_maps.end()) {
        match = it;
      }
    }
  }
  if (match == s_maps.end()) {
    return false;
  }
  out = *match;
  if (match->persistent) {
    s_persistent_maps.fetch_sub(1, std::memory_order_relaxed);
  }
  s_maps.erase(match);
  return true;
}

static uint32_t lookup_mapped_guest_ptr(void* host_ptr) {
  if (!host_ptr) {
    return 0;
  }
  std::lock_guard lk(s_map_mu);
  for (const auto& m : s_maps) {
    if (m.host_ptr == host_ptr) {
      return m.guest_ptr;
    }
  }
  return 0;
}

static GLint query_target_buffer_size(GLenum target) {
  GLint sz = 0;
  if (fexldr_ptr_libGL_glGetBufferParameteriv) {
    fexldr_ptr_libGL_glGetBufferParameteriv(target, GL_BUFFER_SIZE, &sz);
  }
  return sz > 0 ? sz : 0;
}

static GLint query_named_buffer_size(GLuint buffer) {
  GLint sz = 0;
  if (fexldr_ptr_libGL_glGetNamedBufferParameteriv) {
    fexldr_ptr_libGL_glGetNamedBufferParameteriv(buffer, GL_BUFFER_SIZE, &sz);
  } else if (fexldr_ptr_libGL_glGetNamedBufferParameterivEXT) {
    fexldr_ptr_libGL_glGetNamedBufferParameterivEXT(buffer, GL_BUFFER_SIZE, &sz);
  } else if (fexldr_ptr_libGL_glXGetProcAddress) {
    auto fn = reinterpret_cast<fexldr_type_libGL_glGetNamedBufferParameteriv*>(
      fexldr_ptr_libGL_glXGetProcAddress(reinterpret_cast<const GLubyte*>("glGetNamedBufferParameteriv")));
    if (fn) {
      fn(buffer, GL_BUFFER_SIZE, &sz);
    }
  }
  return sz > 0 ? sz : 0;
}

static std::atomic<fexldr_type_libGL_glMapBuffer*> s_real_glMapBuffer {nullptr};
static void* wrap_glMapBuffer(GLenum target, GLenum access) {
  void* hp = s_real_glMapBuffer.load(std::memory_order_acquire)(target, access);
  if (!hp) return nullptr;
  GLuint buf = get_bound_buffer_id(target);
  size_t len = static_cast<size_t>(query_target_buffer_size(target));
  bool readable = (access != GL_WRITE_ONLY);
  bool writable = (access != GL_READ_ONLY);
  return shadow_register_map(buf, hp, len, readable, writable, false, false);
}
static void (*reg_glMapBuffer(void (*real_fn)()))() {
  s_real_glMapBuffer.store(reinterpret_cast<fexldr_type_libGL_glMapBuffer*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glMapBuffer);
}

static std::atomic<fexldr_type_libGL_glMapBufferARB*> s_real_glMapBufferARB {nullptr};
static void* wrap_glMapBufferARB(GLenum target, GLenum access) {
  void* hp = s_real_glMapBufferARB.load(std::memory_order_acquire)(target, access);
  if (!hp) return nullptr;
  GLuint buf = get_bound_buffer_id(target);
  size_t len = static_cast<size_t>(query_target_buffer_size(target));
  bool readable = (access != GL_WRITE_ONLY);
  bool writable = (access != GL_READ_ONLY);
  return shadow_register_map(buf, hp, len, readable, writable, false, false);
}
static void (*reg_glMapBufferARB(void (*real_fn)()))() {
  s_real_glMapBufferARB.store(reinterpret_cast<fexldr_type_libGL_glMapBufferARB*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glMapBufferARB);
}

static std::atomic<fexldr_type_libGL_glMapBufferRange*> s_real_glMapBufferRange {nullptr};
static void* wrap_glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
  void* hp = s_real_glMapBufferRange.load(std::memory_order_acquire)(target, offset, length, access);
  if (!hp) return nullptr;
  GLuint buf = get_bound_buffer_id(target);
  bool flush_explicit = (access & GL_MAP_FLUSH_EXPLICIT_BIT) != 0;
  bool invalidated = (access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT)) != 0;
  bool readable = ((access & GL_MAP_READ_BIT) != 0) || (!invalidated && !flush_explicit);
  bool writable = (access & GL_MAP_WRITE_BIT) != 0;
  bool persistent = (access & GL_MAP_PERSISTENT_BIT) != 0;
  return shadow_register_map(buf, hp, length > 0 ? static_cast<size_t>(length) : 0, readable, writable, flush_explicit, persistent);
}
static void (*reg_glMapBufferRange(void (*real_fn)()))() {
  s_real_glMapBufferRange.store(reinterpret_cast<fexldr_type_libGL_glMapBufferRange*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glMapBufferRange);
}

static std::atomic<fexldr_type_libGL_glMapNamedBuffer*> s_real_glMapNamedBuffer {nullptr};
static void* wrap_glMapNamedBuffer(GLuint buffer, GLenum access) {
  void* hp = s_real_glMapNamedBuffer.load(std::memory_order_acquire)(buffer, access);
  if (!hp) return nullptr;
  size_t len = static_cast<size_t>(query_named_buffer_size(buffer));
  bool readable = (access != GL_WRITE_ONLY);
  bool writable = (access != GL_READ_ONLY);
  return shadow_register_map(buffer, hp, len, readable, writable, false, false);
}
static void (*reg_glMapNamedBuffer(void (*real_fn)()))() {
  s_real_glMapNamedBuffer.store(reinterpret_cast<fexldr_type_libGL_glMapNamedBuffer*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glMapNamedBuffer);
}

static std::atomic<fexldr_type_libGL_glMapNamedBufferEXT*> s_real_glMapNamedBufferEXT {nullptr};
static void* wrap_glMapNamedBufferEXT(GLuint buffer, GLenum access) {
  void* hp = s_real_glMapNamedBufferEXT.load(std::memory_order_acquire)(buffer, access);
  if (!hp) return nullptr;
  size_t len = static_cast<size_t>(query_named_buffer_size(buffer));
  bool readable = (access != GL_WRITE_ONLY);
  bool writable = (access != GL_READ_ONLY);
  return shadow_register_map(buffer, hp, len, readable, writable, false, false);
}
static void (*reg_glMapNamedBufferEXT(void (*real_fn)()))() {
  s_real_glMapNamedBufferEXT.store(reinterpret_cast<fexldr_type_libGL_glMapNamedBufferEXT*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glMapNamedBufferEXT);
}

static std::atomic<fexldr_type_libGL_glMapNamedBufferRange*> s_real_glMapNamedBufferRange {nullptr};
static void* wrap_glMapNamedBufferRange(GLuint buffer, GLintptr offset, GLsizeiptr length, GLbitfield access) {
  void* hp = s_real_glMapNamedBufferRange.load(std::memory_order_acquire)(buffer, offset, length, access);
  if (!hp) return nullptr;
  bool flush_explicit = (access & GL_MAP_FLUSH_EXPLICIT_BIT) != 0;
  bool invalidated = (access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT)) != 0;
  bool readable = ((access & GL_MAP_READ_BIT) != 0) || (!invalidated && !flush_explicit);
  bool writable = (access & GL_MAP_WRITE_BIT) != 0;
  bool persistent = (access & GL_MAP_PERSISTENT_BIT) != 0;
  return shadow_register_map(buffer, hp, length > 0 ? static_cast<size_t>(length) : 0, readable, writable, flush_explicit, persistent);
}
static void (*reg_glMapNamedBufferRange(void (*real_fn)()))() {
  s_real_glMapNamedBufferRange.store(reinterpret_cast<fexldr_type_libGL_glMapNamedBufferRange*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glMapNamedBufferRange);
}

static std::atomic<fexldr_type_libGL_glMapNamedBufferRangeEXT*> s_real_glMapNamedBufferRangeEXT {nullptr};
static void* wrap_glMapNamedBufferRangeEXT(GLuint buffer, GLintptr offset, GLsizeiptr length, GLbitfield access) {
  void* hp = s_real_glMapNamedBufferRangeEXT.load(std::memory_order_acquire)(buffer, offset, length, access);
  if (!hp) return nullptr;
  bool flush_explicit = (access & GL_MAP_FLUSH_EXPLICIT_BIT) != 0;
  bool invalidated = (access & (GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT)) != 0;
  bool readable = ((access & GL_MAP_READ_BIT) != 0) || (!invalidated && !flush_explicit);
  bool writable = (access & GL_MAP_WRITE_BIT) != 0;
  bool persistent = (access & GL_MAP_PERSISTENT_BIT) != 0;
  return shadow_register_map(buffer, hp, length > 0 ? static_cast<size_t>(length) : 0, readable, writable, flush_explicit, persistent);
}
static void (*reg_glMapNamedBufferRangeEXT(void (*real_fn)()))() {
  s_real_glMapNamedBufferRangeEXT.store(reinterpret_cast<fexldr_type_libGL_glMapNamedBufferRangeEXT*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glMapNamedBufferRangeEXT);
}

static std::atomic<fexldr_type_libGL_glFlushMappedBufferRange*> s_real_glFlushMappedBufferRange {nullptr};
static void wrap_glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
  shadow_flush_range(get_bound_buffer_id(target), offset, length);
  s_real_glFlushMappedBufferRange.load(std::memory_order_acquire)(target, offset, length);
}
static void (*reg_glFlushMappedBufferRange(void (*real_fn)()))() {
  s_real_glFlushMappedBufferRange.store(reinterpret_cast<fexldr_type_libGL_glFlushMappedBufferRange*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glFlushMappedBufferRange);
}

static std::atomic<fexldr_type_libGL_glFlushMappedNamedBufferRange*> s_real_glFlushMappedNamedBufferRange {nullptr};
static void wrap_glFlushMappedNamedBufferRange(GLuint buffer, GLintptr offset, GLsizeiptr length) {
  shadow_flush_range(buffer, offset, length);
  s_real_glFlushMappedNamedBufferRange.load(std::memory_order_acquire)(buffer, offset, length);
}
static void (*reg_glFlushMappedNamedBufferRange(void (*real_fn)()))() {
  s_real_glFlushMappedNamedBufferRange.store(reinterpret_cast<fexldr_type_libGL_glFlushMappedNamedBufferRange*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glFlushMappedNamedBufferRange);
}

static std::atomic<fexldr_type_libGL_glFlushMappedNamedBufferRangeEXT*> s_real_glFlushMappedNamedBufferRangeEXT {nullptr};
static void wrap_glFlushMappedNamedBufferRangeEXT(GLuint buffer, GLintptr offset, GLsizeiptr length) {
  shadow_flush_range(buffer, offset, length);
  s_real_glFlushMappedNamedBufferRangeEXT.load(std::memory_order_acquire)(buffer, offset, length);
}
static void (*reg_glFlushMappedNamedBufferRangeEXT(void (*real_fn)()))() {
  s_real_glFlushMappedNamedBufferRangeEXT.store(reinterpret_cast<fexldr_type_libGL_glFlushMappedNamedBufferRangeEXT*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glFlushMappedNamedBufferRangeEXT);
}

static GLboolean finish_unmap_shadow(GLuint buffer, GLboolean (*do_unmap)(void*), void* ctx_arg) {
  MappedShadow32 m {};
  bool has = shadow_take_for_unmap(buffer, m);
  if (has && m.writable && !m.flush_explicit && m.length > 0) {
    memcpy(m.host_ptr, reinterpret_cast<const void*>(fex_low_to_host_addr(m.guest_ptr)), m.length);
  }
  GLboolean res = do_unmap(ctx_arg);
  if (has && GuestFree) {
    GuestFree(reinterpret_cast<void*>(static_cast<uintptr_t>(m.guest_ptr)));
  }
  return res;
}

static std::atomic<fexldr_type_libGL_glUnmapBuffer*> s_real_glUnmapBuffer {nullptr};
static GLboolean wrap_glUnmapBuffer(GLenum target) {
  GLuint buf = get_bound_buffer_id(target);
  return finish_unmap_shadow(buf, [](void* p) {
    return s_real_glUnmapBuffer.load(std::memory_order_acquire)(*static_cast<GLenum*>(p));
  }, &target);
}
static void (*reg_glUnmapBuffer(void (*real_fn)()))() {
  s_real_glUnmapBuffer.store(reinterpret_cast<fexldr_type_libGL_glUnmapBuffer*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glUnmapBuffer);
}

static std::atomic<fexldr_type_libGL_glUnmapBufferARB*> s_real_glUnmapBufferARB {nullptr};
static GLboolean wrap_glUnmapBufferARB(GLenum target) {
  GLuint buf = get_bound_buffer_id(target);
  return finish_unmap_shadow(buf, [](void* p) {
    return s_real_glUnmapBufferARB.load(std::memory_order_acquire)(*static_cast<GLenum*>(p));
  }, &target);
}
static void (*reg_glUnmapBufferARB(void (*real_fn)()))() {
  s_real_glUnmapBufferARB.store(reinterpret_cast<fexldr_type_libGL_glUnmapBufferARB*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glUnmapBufferARB);
}

static std::atomic<fexldr_type_libGL_glUnmapNamedBuffer*> s_real_glUnmapNamedBuffer {nullptr};
static GLboolean wrap_glUnmapNamedBuffer(GLuint buffer) {
  return finish_unmap_shadow(buffer, [](void* p) {
    return s_real_glUnmapNamedBuffer.load(std::memory_order_acquire)(*static_cast<GLuint*>(p));
  }, &buffer);
}
static void (*reg_glUnmapNamedBuffer(void (*real_fn)()))() {
  s_real_glUnmapNamedBuffer.store(reinterpret_cast<fexldr_type_libGL_glUnmapNamedBuffer*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glUnmapNamedBuffer);
}

static std::atomic<fexldr_type_libGL_glUnmapNamedBufferEXT*> s_real_glUnmapNamedBufferEXT {nullptr};
static GLboolean wrap_glUnmapNamedBufferEXT(GLuint buffer) {
  return finish_unmap_shadow(buffer, [](void* p) {
    return s_real_glUnmapNamedBufferEXT.load(std::memory_order_acquire)(*static_cast<GLuint*>(p));
  }, &buffer);
}
static void (*reg_glUnmapNamedBufferEXT(void (*real_fn)()))() {
  s_real_glUnmapNamedBufferEXT.store(reinterpret_cast<fexldr_type_libGL_glUnmapNamedBufferEXT*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glUnmapNamedBufferEXT);
}

// A buffer deleted while mapped is unmapped with it: its shadow goes back to the program's heap.
static std::atomic<fexldr_type_libGL_glDeleteBuffers*> s_real_glDeleteBuffers {nullptr};
static void wrap_glDeleteBuffers(GLsizei n, const GLuint* buffers) {
  const GLuint* ids = fex_low_to_host_ptr(buffers);
  for (GLsizei i = 0; ids && i < n; i++) {
    shadow_drop_buffer(ids[i]);
  }
  s_real_glDeleteBuffers.load(std::memory_order_acquire)(n, buffers);
}
static void (*reg_glDeleteBuffers(void (*real_fn)()))() {
  s_real_glDeleteBuffers.store(reinterpret_cast<fexldr_type_libGL_glDeleteBuffers*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glDeleteBuffers);
}

static std::atomic<fexldr_type_libGL_glDeleteBuffersARB*> s_real_glDeleteBuffersARB {nullptr};
static void wrap_glDeleteBuffersARB(GLsizei n, const GLuint* buffers) {
  const GLuint* ids = fex_low_to_host_ptr(buffers);
  for (GLsizei i = 0; ids && i < n; i++) {
    shadow_drop_buffer(ids[i]);
  }
  s_real_glDeleteBuffersARB.load(std::memory_order_acquire)(n, buffers);
}
static void (*reg_glDeleteBuffersARB(void (*real_fn)()))() {
  s_real_glDeleteBuffersARB.store(reinterpret_cast<fexldr_type_libGL_glDeleteBuffersARB*>(real_fn),
                                  std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glDeleteBuffersARB);
}

// Handle recycling, GLsync ptr labels, and persistent shadow flushes
static std::atomic<fexldr_type_libGL_glDeleteSync*> s_real_glDeleteSync {nullptr};
static void wrap_glDeleteSync(GLsync sync) {
  s_real_glDeleteSync.load(std::memory_order_acquire)(sync);
  fex_free_opaque_handle(sync);
}
static void (*reg_glDeleteSync(void (*real_fn)()))() {
  s_real_glDeleteSync.store(reinterpret_cast<fexldr_type_libGL_glDeleteSync*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glDeleteSync);
}

static std::atomic<fexldr_type_libGL_glXDestroyContext*> s_real_glXDestroyContext {nullptr};
static void wrap_glXDestroyContext(Display* dpy, GLXContext ctx) {
  void* cur = get_current_glx_ctx();
  s_real_glXDestroyContext.load(std::memory_order_acquire)(dpy, ctx);
  if (ctx && reinterpret_cast<void*>(ctx) != cur) {
    fex_free_opaque_handle(ctx);
  }
}
static void (*reg_glXDestroyContext(void (*real_fn)()))() {
  s_real_glXDestroyContext.store(reinterpret_cast<fexldr_type_libGL_glXDestroyContext*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glXDestroyContext);
}

static std::atomic<fexldr_type_libGL_glObjectPtrLabel*> s_real_glObjectPtrLabel {nullptr};
static void wrap_glObjectPtrLabel(const void* ptr, GLsizei length, const GLchar* label) {
  const void* host_sync = reinterpret_cast<const void*>(fex_unbox_opaque_handle(reinterpret_cast<uintptr_t>(ptr)));
  s_real_glObjectPtrLabel.load(std::memory_order_acquire)(host_sync, length, label);
}
static void (*reg_glObjectPtrLabel(void (*real_fn)()))() {
  s_real_glObjectPtrLabel.store(reinterpret_cast<fexldr_type_libGL_glObjectPtrLabel*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glObjectPtrLabel);
}

static std::atomic<fexldr_type_libGL_glGetObjectPtrLabel*> s_real_glGetObjectPtrLabel {nullptr};
static void wrap_glGetObjectPtrLabel(const void* ptr, GLsizei bufSize, GLsizei* length, GLchar* label) {
  const void* host_sync = reinterpret_cast<const void*>(fex_unbox_opaque_handle(reinterpret_cast<uintptr_t>(ptr)));
  s_real_glGetObjectPtrLabel.load(std::memory_order_acquire)(host_sync, bufSize, length, label);
}
static void (*reg_glGetObjectPtrLabel(void (*real_fn)()))() {
  s_real_glGetObjectPtrLabel.store(reinterpret_cast<fexldr_type_libGL_glGetObjectPtrLabel*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glGetObjectPtrLabel);
}

static std::atomic<fexldr_type_libGL_glXSwapBuffers*> s_real_glXSwapBuffers {nullptr};
static void wrap_glXSwapBuffers(Display* dpy, GLXDrawable drawable) {
  shadow_flush_persistent();
  s_real_glXSwapBuffers.load(std::memory_order_acquire)(dpy, drawable);
}
static void (*reg_glXSwapBuffers(void (*real_fn)()))() {
  s_real_glXSwapBuffers.store(reinterpret_cast<fexldr_type_libGL_glXSwapBuffers*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glXSwapBuffers);
}

static std::atomic<fexldr_type_libGL_glFenceSync*> s_real_glFenceSync {nullptr};
static GLsync wrap_glFenceSync(GLenum condition, GLbitfield flags) {
  shadow_flush_persistent();
  return s_real_glFenceSync.load(std::memory_order_acquire)(condition, flags);
}
static void (*reg_glFenceSync(void (*real_fn)()))() {
  s_real_glFenceSync.store(reinterpret_cast<fexldr_type_libGL_glFenceSync*>(real_fn), std::memory_order_release);
  return reinterpret_cast<void (*)()>(&wrap_glFenceSync);
}
#endif // IS_32BIT_THUNK

#define GL_LOW4G_FOR_EACH_COMMON(M) \
  M(glBufferData) \
  M(glBufferDataARB) \
  M(glBufferSubData) \
  M(glBufferSubDataARB) \
  M(glGetBufferSubData) \
  M(glGetBufferSubDataARB) \
  M(glNamedBufferData) \
  M(glNamedBufferDataEXT) \
  M(glNamedBufferSubData) \
  M(glNamedBufferSubDataEXT) \
  M(glGetNamedBufferSubData) \
  M(glGetNamedBufferSubDataEXT) \
  M(glBufferStorage) \
  M(glNamedBufferStorage) \
  M(glNamedBufferStorageEXT) \
  M(glClearBufferData) \
  M(glClearBufferSubData) \
  M(glClearNamedBufferData) \
  M(glClearNamedBufferDataEXT) \
  M(glClearNamedBufferSubData) \
  M(glClearNamedBufferSubDataEXT) \
  M(glClearTexImage) \
  M(glClearTexSubImage) \
  M(glProgramBinary) \
  M(glGetProgramBinary) \
  M(glShaderBinary) \
  M(glProgramStringARB) \
  M(glGetProgramStringARB) \
  M(glNamedProgramStringEXT) \
  M(glGetNamedProgramStringEXT) \
  M(glCallLists) \
  M(glTexImage1D) \
  M(glTexImage2D) \
  M(glTexImage3D) \
  M(glTexImage3DEXT) \
  M(glTexSubImage1D) \
  M(glTexSubImage1DEXT) \
  M(glTexSubImage2D) \
  M(glTexSubImage2DEXT) \
  M(glTexSubImage3D) \
  M(glTexSubImage3DEXT) \
  M(glCompressedTexImage1D) \
  M(glCompressedTexImage1DARB) \
  M(glCompressedTexImage2D) \
  M(glCompressedTexImage2DARB) \
  M(glCompressedTexImage3D) \
  M(glCompressedTexImage3DARB) \
  M(glCompressedTexSubImage1D) \
  M(glCompressedTexSubImage1DARB) \
  M(glCompressedTexSubImage2D) \
  M(glCompressedTexSubImage2DARB) \
  M(glCompressedTexSubImage3D) \
  M(glCompressedTexSubImage3DARB) \
  M(glTextureSubImage1D) \
  M(glTextureSubImage2D) \
  M(glTextureSubImage3D) \
  M(glTextureImage1DEXT) \
  M(glTextureImage2DEXT) \
  M(glTextureImage3DEXT) \
  M(glTextureSubImage1DEXT) \
  M(glTextureSubImage2DEXT) \
  M(glTextureSubImage3DEXT) \
  M(glCompressedTextureSubImage1D) \
  M(glCompressedTextureSubImage2D) \
  M(glCompressedTextureSubImage3D) \
  M(glCompressedTextureImage1DEXT) \
  M(glCompressedTextureImage2DEXT) \
  M(glCompressedTextureImage3DEXT) \
  M(glCompressedTextureSubImage1DEXT) \
  M(glCompressedTextureSubImage2DEXT) \
  M(glCompressedTextureSubImage3DEXT) \
  M(glDrawPixels) \
  M(glReadPixels) \
  M(glReadnPixels) \
  M(glReadnPixelsARB) \
  M(glGetTexImage) \
  M(glGetnTexImage) \
  M(glGetnTexImageARB) \
  M(glGetCompressedTexImage) \
  M(glGetCompressedTexImageARB) \
  M(glGetnCompressedTexImage) \
  M(glGetnCompressedTexImageARB) \
  M(glGetTextureImage) \
  M(glGetTextureImageEXT) \
  M(glGetTextureSubImage) \
  M(glGetCompressedTextureImage) \
  M(glGetCompressedTextureImageEXT) \
  M(glGetCompressedTextureSubImage) \
  M(glVertexAttribPointer) \
  M(glVertexAttribPointerARB) \
  M(glVertexAttribIPointer) \
  M(glVertexAttribIPointerEXT) \
  M(glVertexAttribLPointer) \
  M(glVertexAttribLPointerEXT) \
  M(glVertexPointer) \
  M(glNormalPointer) \
  M(glColorPointer) \
  M(glTexCoordPointer) \
  M(glIndexPointer) \
  M(glEdgeFlagPointer) \
  M(glSecondaryColorPointer) \
  M(glFogCoordPointer) \
  M(glInterleavedArrays) \
  M(glDrawElements) \
  M(glDrawElementsInstanced) \
  M(glDrawElementsInstancedARB) \
  M(glDrawElementsInstancedEXT) \
  M(glDrawElementsBaseVertex) \
  M(glDrawElementsInstancedBaseVertex) \
  M(glDrawElementsInstancedBaseInstance) \
  M(glDrawElementsInstancedBaseVertexBaseInstance) \
  M(glDrawRangeElements) \
  M(glDrawRangeElementsEXT) \
  M(glDrawRangeElementsBaseVertex) \
  M(glDrawArraysIndirect) \
  M(glDrawElementsIndirect) \
  M(glMultiDrawArraysIndirect) \
  M(glMultiDrawElementsIndirect) \
  M(glMultiDrawArraysIndirectCount) \
  M(glMultiDrawArraysIndirectCountARB) \
  M(glMultiDrawElementsIndirectCount) \
  M(glMultiDrawElementsIndirectCountARB)

#ifdef IS_32BIT_THUNK
#define GL_LOW4G_FOR_EACH_32(M) \
  M(glGetString) \
  M(glGetStringi) \
  M(glXGetClientString) \
  M(glXQueryExtensionsString) \
  M(glXQueryServerString) \
  M(glXQueryCurrentRendererStringMESA) \
  M(glXQueryRendererStringMESA) \
  M(glMapBuffer) \
  M(glMapBufferARB) \
  M(glMapBufferRange) \
  M(glMapNamedBuffer) \
  M(glMapNamedBufferEXT) \
  M(glMapNamedBufferRange) \
  M(glMapNamedBufferRangeEXT) \
  M(glFlushMappedBufferRange) \
  M(glFlushMappedNamedBufferRange) \
  M(glFlushMappedNamedBufferRangeEXT) \
  M(glUnmapBuffer) \
  M(glUnmapBufferARB) \
  M(glUnmapNamedBuffer) \
  M(glUnmapNamedBufferEXT) \
  M(glDeleteBuffers) \
  M(glDeleteBuffersARB) \
  M(glDeleteSync) \
  M(glXDestroyContext) \
  M(glObjectPtrLabel) \
  M(glGetObjectPtrLabel) \
  M(glXSwapBuffers) \
  M(glFenceSync)
#endif

static void (*wrap_proc_addr(std::string_view name, void (*real_fn)()))() {
  if (!real_fn) return nullptr;
#define TRY_WRAP(fn) if (name == #fn) return reg_##fn(real_fn);
  GL_LOW4G_FOR_EACH_COMMON(TRY_WRAP)
#ifdef IS_32BIT_THUNK
  GL_LOW4G_FOR_EACH_32(TRY_WRAP)
#endif
#undef TRY_WRAP
  return real_fn;
}

static void wrap_static_loaders() {
#define WRAP_LDR(fn) if (fexldr_ptr_libGL_##fn) fexldr_ptr_libGL_##fn = reinterpret_cast<decltype(fexldr_ptr_libGL_##fn)>(reg_##fn(reinterpret_cast<void (*)()>(fexldr_ptr_libGL_##fn)));
  GL_LOW4G_FOR_EACH_COMMON(WRAP_LDR)
#ifdef IS_32BIT_THUNK
  GL_LOW4G_FOR_EACH_32(WRAP_LDR)
#endif
#undef WRAP_LDR
}

} // namespace gl_low4g

auto fexfn_impl_libGL_glXGetProcAddress(const GLubyte* name) -> void (*)() {
  using VoidFn = void (*)();
  std::string_view name_sv {reinterpret_cast<const char*>(name)};
  VoidFn ret = nullptr;
  if (name_sv == "glCompileShaderIncludeARB") {
    ret = (VoidFn)fexfn_impl_libGL_glCompileShaderIncludeARB;
  } else if (name_sv == "glCreateShaderProgramv") {
    ret = (VoidFn)fexfn_impl_libGL_glCreateShaderProgramv;
  } else if (name_sv == "glGetBufferPointerv") {
    ret = (VoidFn)fexfn_impl_libGL_glGetBufferPointerv;
  } else if (name_sv == "glGetBufferPointervARB") {
    ret = (VoidFn)fexfn_impl_libGL_glGetBufferPointervARB;
  } else if (name_sv == "glGetNamedBufferPointerv") {
    ret = (VoidFn)fexfn_impl_libGL_glGetNamedBufferPointerv;
  } else if (name_sv == "glGetNamedBufferPointervEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glGetNamedBufferPointervEXT;
  } else if (name_sv == "glGetPointerv") {
    ret = (VoidFn)fexfn_impl_libGL_glGetPointerv;
  } else if (name_sv == "glGetPointervEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glGetPointervEXT;
  } else if (name_sv == "glGetPointeri_vEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glGetPointeri_vEXT;
  } else if (name_sv == "glGetPointerIndexedvEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glGetPointerIndexedvEXT;
  } else if (name_sv == "glGetVariantPointervEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glGetVariantPointervEXT;
  } else if (name_sv == "glGetVertexAttribPointervARB") {
    ret = (VoidFn)fexfn_impl_libGL_glGetVertexAttribPointervARB;
  } else if (name_sv == "glGetVertexAttribPointerv") {
    ret = (VoidFn)fexfn_impl_libGL_glGetVertexAttribPointerv;
  } else if (name_sv == "glGetVertexAttribPointervNV") {
    ret = (VoidFn)fexfn_impl_libGL_glGetVertexAttribPointervNV;
  } else if (name_sv == "glGetVertexArrayPointeri_vEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glGetVertexArrayPointeri_vEXT;
  } else if (name_sv == "glGetVertexArrayPointervEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glGetVertexArrayPointervEXT;
  } else if (name_sv == "glShaderSource") {
    ret = (VoidFn)fexfn_impl_libGL_glShaderSource;
  } else if (name_sv == "glShaderSourceARB") {
    ret = (VoidFn)fexfn_impl_libGL_glShaderSourceARB;
#ifdef IS_32BIT_THUNK
  } else if (name_sv == "glBindBuffersRange") {
    ret = (VoidFn)fexfn_impl_libGL_glBindBuffersRange;
  } else if (name_sv == "glBindVertexBuffers") {
    ret = (VoidFn)fexfn_impl_libGL_glBindVertexBuffers;
  } else if (name_sv == "glGetUniformIndices") {
    ret = (VoidFn)fexfn_impl_libGL_glGetUniformIndices;
  } else if (name_sv == "glVertexArrayVertexBuffers") {
    ret = (VoidFn)fexfn_impl_libGL_glVertexArrayVertexBuffers;
#endif
  } else if (name_sv == "glXChooseFBConfig") {
    ret = (VoidFn)fexfn_impl_libGL_glXChooseFBConfig;
  } else if (name_sv == "glXChooseFBConfigSGIX") {
    ret = (VoidFn)fexfn_impl_libGL_glXChooseFBConfigSGIX;
  } else if (name_sv == "glXGetCurrentDisplay") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetCurrentDisplay;
  } else if (name_sv == "glXGetCurrentDisplayEXT") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetCurrentDisplayEXT;
  } else if (name_sv == "glXGetFBConfigs") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetFBConfigs;
  } else if (name_sv == "glXGetFBConfigFromVisualSGIX") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetFBConfigFromVisualSGIX;
  } else if (name_sv == "glXGetVisualFromFBConfigSGIX") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetVisualFromFBConfigSGIX;
  } else if (name_sv == "glXChooseVisual") {
    ret = (VoidFn)fexfn_impl_libGL_glXChooseVisual;
  } else if (name_sv == "glXCreateContext") {
    ret = (VoidFn)fexfn_impl_libGL_glXCreateContext;
  } else if (name_sv == "glXCreateGLXPixmap") {
    ret = (VoidFn)fexfn_impl_libGL_glXCreateGLXPixmap;
  } else if (name_sv == "glXCreateGLXPixmapMESA") {
    ret = (VoidFn)fexfn_impl_libGL_glXCreateGLXPixmapMESA;
  } else if (name_sv == "glXGetConfig") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetConfig;
  } else if (name_sv == "glXGetVisualFromFBConfig") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetVisualFromFBConfig;
#ifdef IS_32BIT_THUNK
  } else if (name_sv == "glXGetSelectedEvent") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetSelectedEvent;
  } else if (name_sv == "glXGetSelectedEventSGIX") {
    ret = (VoidFn)fexfn_impl_libGL_glXGetSelectedEventSGIX;
#endif
  } else {
    VoidFn real = fexldr_ptr_libGL_glXGetProcAddress
                    ? (VoidFn)fexldr_ptr_libGL_glXGetProcAddress((const GLubyte*)name)
                    : (VoidFn)glXGetProcAddress((const GLubyte*)name);
    ret = gl_low4g::wrap_proc_addr(name_sv, real);
  }
#ifdef IS_32BIT_THUNK
  return reinterpret_cast<VoidFn>(fex_register_host_proc(name_sv, reinterpret_cast<uintptr_t>(ret)));
#else
  return ret;
#endif
}

// TODO: unsigned int *glXEnumerateVideoDevicesNV (Display *dpy, int screen, int *nelements);


void fexfn_impl_libGL_glCompileShaderIncludeARB(GLuint a_0, GLsizei Count, guest_layout<const GLchar* const*> a_2, const GLint* a_3) {
#ifndef IS_32BIT_THUNK
  const char* const* sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && Count > 0) {
    auto repacked = (const char**)alloca(Count * sizeof(const char*));
    for (GLsizei i = 0; i < Count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(Count * sizeof(const char*));
  for (GLsizei i = 0; i < Count; ++i) {
    sources[i] = host_layout<const char* const> {a_2.get_pointer()[i]}.data;
  }
#endif
  return fexldr_ptr_libGL_glCompileShaderIncludeARB(a_0, Count, sources, a_3);
}

GLuint fexfn_impl_libGL_glCreateShaderProgramv(GLuint a_0, GLsizei count, guest_layout<const GLchar* const*> a_2) {
#ifndef IS_32BIT_THUNK
  const char* const* sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && count > 0) {
    auto repacked = (const char**)alloca(count * sizeof(const char*));
    for (GLsizei i = 0; i < count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(count * sizeof(const char*));
  for (GLsizei i = 0; i < count; ++i) {
    sources[i] = host_layout<const char* const> {a_2.get_pointer()[i]}.data;
  }
#endif
  return fexldr_ptr_libGL_glCreateShaderProgramv(a_0, count, sources);
}

static guest_layout<void*> host_mapped_out_to_guest(void* HostOut) {
#ifdef IS_32BIT_THUNK
  if (uint32_t shadow = gl_low4g::lookup_mapped_guest_ptr(HostOut)) {
    return guest_layout<void*> {.data = shadow};
  }
#endif
  return to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetBufferPointerv(GLenum a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut = nullptr;
  fexldr_ptr_libGL_glGetBufferPointerv(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = host_mapped_out_to_guest(HostOut);
}

void fexfn_impl_libGL_glGetBufferPointervARB(GLenum a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut = nullptr;
  fexldr_ptr_libGL_glGetBufferPointervARB(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = host_mapped_out_to_guest(HostOut);
}

void fexfn_impl_libGL_glGetNamedBufferPointerv(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut = nullptr;
  fexldr_ptr_libGL_glGetNamedBufferPointerv(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = host_mapped_out_to_guest(HostOut);
}

void fexfn_impl_libGL_glGetNamedBufferPointervEXT(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut = nullptr;
  fexldr_ptr_libGL_glGetNamedBufferPointervEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = host_mapped_out_to_guest(HostOut);
}

void fexfn_impl_libGL_glGetPointerv(GLenum a_0, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointerv(a_0, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetPointervEXT(GLenum a_0, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointervEXT(a_0, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetPointeri_vEXT(GLenum a_0, GLuint a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointeri_vEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetPointerIndexedvEXT(GLenum a_0, GLuint a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetPointerIndexedvEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVariantPointervEXT(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVariantPointervEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexAttribPointervARB(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexAttribPointervARB(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexAttribPointerv(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexAttribPointerv(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexAttribPointervNV(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexAttribPointervNV(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexArrayPointeri_vEXT(GLuint a_0, GLuint a_1, GLenum a_2, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexArrayPointeri_vEXT(a_0, a_1, a_2, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glGetVertexArrayPointervEXT(GLuint a_0, GLenum a_1, guest_layout<void**> GuestOut) {
  void* HostOut;
  fexldr_ptr_libGL_glGetVertexArrayPointervEXT(a_0, a_1, &HostOut);
  *GuestOut.get_pointer() = to_guest(to_host_layout(HostOut));
}

void fexfn_impl_libGL_glShaderSource(GLuint a_0, GLsizei count, guest_layout<const GLchar* const*> a_2, const GLint* a_3) {
#ifndef IS_32BIT_THUNK
  const char* const* sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && count > 0) {
    auto repacked = (const char**)alloca(count * sizeof(const char*));
    for (GLsizei i = 0; i < count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(count * sizeof(const char*));
  for (GLsizei i = 0; i < count; ++i) {
    sources[i] = host_layout<const char* const> {a_2.get_pointer()[i]}.data;
  }
#endif
  return fexldr_ptr_libGL_glShaderSource(a_0, count, sources, a_3);
}

void fexfn_impl_libGL_glShaderSourceARB(GLuint a_0, GLsizei count, guest_layout<const GLcharARB**> a_2, const GLint* a_3) {
#ifndef IS_32BIT_THUNK
  const char** sources = a_2.force_get_host_pointer();
  if (fex_low_mem_base() && sources && count > 0) {
    auto repacked = (const char**)alloca(count * sizeof(const char*));
    for (GLsizei i = 0; i < count; ++i) {
      repacked[i] = fex_low_to_host_ptr(sources[i]);
    }
    sources = repacked;
  }
#else
  auto sources = (const char**)alloca(count * sizeof(const char*));
  for (GLsizei i = 0; i < count; ++i) {
    sources[i] = a_2.get_pointer()[i].force_get_host_pointer();
  }
#endif
  return fexldr_ptr_libGL_glShaderSourceARB(a_0, count, sources, a_3);
}

// Relocate data to guest heap so it can be called with XFree.
// The memory at the given host location will be de-allocated.
template<typename T>
guest_layout<T*> RelocateArrayToGuestHeap(T* Data, int NumItems) {
  if (!Data) {
    return guest_layout<T*> {.data = 0};
  }

  guest_layout<T*> GuestData;
  GuestData.data = reinterpret_cast<uintptr_t>(GuestMalloc(sizeof(guest_layout<T>) * NumItems));
  for (int Index = 0; Index < NumItems; ++Index) {
    GuestData.get_pointer()[Index] = to_guest(to_host_layout(Data[Index]));
  }
  x11_manager.HostXFree(Data);
  return GuestData;
}

// Maps to a host-side XVisualInfo, which must be XFree'ed by the caller.
static XVisualInfo* LookupHostVisualInfo(Display* HostDisplay, guest_layout<XVisualInfo*> GuestInfo) {
  if (!GuestInfo.data) {
    return nullptr;
  }

  int num_matches;
  auto HostInfo = host_layout<XVisualInfo> {*GuestInfo.get_pointer()}.data;
  auto ret = x11_manager.HostXGetVisualInfo(HostDisplay, uint64_t {VisualScreenMask | VisualIDMask}, &HostInfo, &num_matches);
  if (num_matches != 1) {
    fprintf(stderr, "ERROR: Did not find unique host XVisualInfo\n");
    std::abort();
  }
  return ret;
}

// Maps to a guest-side XVisualInfo and destroys the host argument.
static guest_layout<XVisualInfo*> MapToGuestVisualInfo(Display* HostDisplay, XVisualInfo* HostInfo) {
  if (!HostInfo) {
    return guest_layout<XVisualInfo*> {.data = 0};
  }

  auto guest_display = x11_manager.HostToGuestDisplay(HostDisplay);
#ifndef IS_32BIT_THUNK
  int num_matches;
  auto GuestInfo = to_guest(to_host_layout(*HostInfo));
#else
  GuestStackBumpAllocator GuestStack;
  auto& num_matches = *GuestStack.New<int>();
  auto& GuestInfo = *GuestStack.New<guest_layout<XVisualInfo>>(to_guest(to_host_layout(*HostInfo)));
#endif
  auto ret = x11_manager.GuestXGetVisualInfo(guest_display.get_pointer(), VisualScreenMask | VisualIDMask, &GuestInfo, &num_matches);

  if (num_matches != 1) {
    fprintf(stderr, "ERROR: Did not find unique guest XVisualInfo\n");
    std::abort();
  }

  // We effectively relocated the VisualInfo, so free the original one now
  x11_manager.HostXFree(HostInfo);
  guest_layout<XVisualInfo*> GuestRet;
  GuestRet.data = reinterpret_cast<uintptr_t>(ret);
  return GuestRet;
}

guest_layout<GLXFBConfig*> fexfn_impl_libGL_glXChooseFBConfig(Display* Display, int Screen, const int* Attributes, int* NumItems) {
  auto ret = fexldr_ptr_libGL_glXChooseFBConfig(Display, Screen, Attributes, NumItems);
  return RelocateArrayToGuestHeap(ret, *NumItems);
}

guest_layout<GLXFBConfigSGIX*> fexfn_impl_libGL_glXChooseFBConfigSGIX(Display* Display, int Screen, int* Attributes, int* NumItems) {
  auto ret = fexldr_ptr_libGL_glXChooseFBConfigSGIX(Display, Screen, Attributes, NumItems);
  return RelocateArrayToGuestHeap(ret, *NumItems);
}

guest_layout<_XDisplay*> fexfn_impl_libGL_glXGetCurrentDisplay() {
  auto ret = fexldr_ptr_libGL_glXGetCurrentDisplay();
  return x11_manager.HostToGuestDisplay(ret);
}

guest_layout<_XDisplay*> fexfn_impl_libGL_glXGetCurrentDisplayEXT() {
  auto ret = fexldr_ptr_libGL_glXGetCurrentDisplayEXT();
  return x11_manager.HostToGuestDisplay(ret);
}

guest_layout<GLXFBConfig*> fexfn_impl_libGL_glXGetFBConfigs(Display* Display, int Screen, int* NumItems) {
  auto ret = fexldr_ptr_libGL_glXGetFBConfigs(Display, Screen, NumItems);
  return RelocateArrayToGuestHeap(ret, *NumItems);
}

GLXFBConfigSGIX fexfn_impl_libGL_glXGetFBConfigFromVisualSGIX(Display* Display, guest_layout<XVisualInfo*> Info) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXGetFBConfigFromVisualSGIX(Display, HostInfo);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

guest_layout<XVisualInfo*> fexfn_impl_libGL_glXGetVisualFromFBConfigSGIX(Display* Display, GLXFBConfigSGIX Config) {
  return MapToGuestVisualInfo(Display, fexldr_ptr_libGL_glXGetVisualFromFBConfigSGIX(Display, Config));
}

guest_layout<XVisualInfo*> fexfn_impl_libGL_glXChooseVisual(Display* Display, int Screen, int* Attributes) {
  return MapToGuestVisualInfo(Display, fexldr_ptr_libGL_glXChooseVisual(Display, Screen, Attributes));
}

GLXContext fexfn_impl_libGL_glXCreateContext(Display* Display, guest_layout<XVisualInfo*> Info, GLXContext ShareList, Bool Direct) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXCreateContext(Display, HostInfo, ShareList, Direct);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

GLXPixmap fexfn_impl_libGL_glXCreateGLXPixmap(Display* Display, guest_layout<XVisualInfo*> Info, Pixmap Pixmap) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXCreateGLXPixmap(Display, HostInfo, Pixmap);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

GLXPixmap fexfn_impl_libGL_glXCreateGLXPixmapMESA(Display* Display, guest_layout<XVisualInfo*> Info, Pixmap Pixmap, Colormap Colormap) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXCreateGLXPixmapMESA(Display, HostInfo, Pixmap, Colormap);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

int fexfn_impl_libGL_glXGetConfig(Display* Display, guest_layout<XVisualInfo*> Info, int Attribute, int* Value) {
  auto HostInfo = LookupHostVisualInfo(Display, Info);
  auto ret = fexldr_ptr_libGL_glXGetConfig(Display, HostInfo, Attribute, Value);
  x11_manager.HostXFree(HostInfo);
  return ret;
}

guest_layout<XVisualInfo*> fexfn_impl_libGL_glXGetVisualFromFBConfig(Display* Display, GLXFBConfig Config) {
  return MapToGuestVisualInfo(Display, fexldr_ptr_libGL_glXGetVisualFromFBConfig(Display, Config));
}

#ifdef IS_32BIT_THUNK
void fexfn_impl_libGL_glBindBuffersRange(GLenum a_0, GLuint a_1, GLsizei Count, const GLuint* a_3, guest_layout<const int*> Offsets,
                                         guest_layout<const int*> Sizes) {
  GLintptr* HostOffsets = nullptr;
  GLsizeiptr* HostSizes = nullptr;
  if (Count > 0 && Offsets.get_pointer()) {
    HostOffsets = (GLintptr*)alloca(Count * sizeof(GLintptr));
    for (int i = 0; i < Count; ++i) {
      HostOffsets[i] = Offsets.get_pointer()[i].data;
    }
  }
  if (Count > 0 && Sizes.get_pointer()) {
    HostSizes = (GLsizeiptr*)alloca(Count * sizeof(GLsizeiptr));
    for (int i = 0; i < Count; ++i) {
      HostSizes[i] = Sizes.get_pointer()[i].data;
    }
  }
  return fexldr_ptr_libGL_glBindBuffersRange(a_0, a_1, Count, a_3, HostOffsets, HostSizes);
}

void fexfn_impl_libGL_glBindVertexBuffers(GLuint a_0, GLsizei count, const GLuint* a_2, guest_layout<const int*> Offsets, const GLsizei* a_4) {
  GLintptr* HostOffsets = nullptr;
  if (count > 0 && Offsets.get_pointer()) {
    HostOffsets = (GLintptr*)alloca(count * sizeof(GLintptr));
    for (int i = 0; i < count; ++i) {
      HostOffsets[i] = Offsets.get_pointer()[i].data;
    }
  }
  fexldr_ptr_libGL_glBindVertexBuffers(a_0, count, a_2, HostOffsets, a_4);
}

void fexfn_impl_libGL_glGetUniformIndices(GLuint a_0, GLsizei Count, guest_layout<const GLchar* const*> Names, GLuint* a_3) {
  auto HostNames = (const GLchar**)alloca(Count * sizeof(GLintptr));
  for (int i = 0; i < Count; ++i) {
    HostNames[i] = host_layout<const char* const> {Names.get_pointer()[i]}.data;
  }
  fexldr_ptr_libGL_glGetUniformIndices(a_0, Count, HostNames, a_3);
}

void fexfn_impl_libGL_glVertexArrayVertexBuffers(GLuint a_0, GLuint a_1, GLsizei count, const GLuint* a_3, guest_layout<const int*> Offsets,
                                                 const GLsizei* a_5) {
  GLintptr* HostOffsets = nullptr;
  if (count > 0 && Offsets.get_pointer()) {
    HostOffsets = (GLintptr*)alloca(count * sizeof(GLintptr));
    for (int i = 0; i < count; ++i) {
      HostOffsets[i] = Offsets.get_pointer()[i].data;
    }
  }
  fexldr_ptr_libGL_glVertexArrayVertexBuffers(a_0, a_1, count, a_3, HostOffsets, a_5);
}

void fexfn_impl_libGL_glXGetSelectedEvent(Display* Display, GLXDrawable Drawable, guest_layout<uint32_t*> Mask) {
  unsigned long HostMask;
  fexldr_ptr_libGL_glXGetSelectedEvent(Display, Drawable, &HostMask);
  *Mask.get_pointer() = HostMask;
}
void fexfn_impl_libGL_glXGetSelectedEventSGIX(Display* Display, GLXDrawable Drawable, guest_layout<uint32_t*> Mask) {
  unsigned long HostMask;
  fexldr_ptr_libGL_glXGetSelectedEventSGIX(Display, Drawable, &HostMask);
  *Mask.get_pointer() = HostMask;
}
#endif

extern "C" {
ExportEntry* fexthunks_exports_libGL() {
  if (!fexldr_init_libGL()) {
    return nullptr;
  }
  gl_low4g::wrap_static_loaders();
  return exports;
}
}
