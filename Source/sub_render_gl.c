// Copyright 2026 Courville Software
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "sub_render_gl.h"
#include "sub_engine.h"
#include "gfx_layout.h"
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <pthread.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "debug.h"
#include <stdint.h>
#include <time.h>

#define DBG if(Debug[DBG_SUB])

struct SUB_RENDERER {
    ANativeWindow  *window;
    pthread_t       thread;
    pthread_mutex_t lock;
    int             running;
    int             ui_mode; // 0 = 2D, 1 = SBS, 2 = TB
    const SUB_FRAME *current_frame;
    int              pending_redraw; // unified "something changed, redraw regardless"
    uint64_t         applied_generation; // highest wakeup_generation this thread has finished a poll+store pass for
    uint64_t         frame_generation;   // identity of what current_frame currently means: bumped, under
                                         // lock, on EVERY visible change -- a new frame, a clear of
                                         // visible content (empty frame or track close/open). Never
                                         // bumped for "still the same thing". Always read together
                                         // with current_frame in one critical section; see
                                         // sub_render_gl_fill_bitmap().
    pthread_cond_t   frame_cond;         // broadcast whenever applied_generation advances
    GLuint           gl_program;
    GLint            gl_max_texture_size;
    GLint            attrib_pos;
    GLint            attrib_tex;
    void            *engine;
    sub_render_change_cb change_cb;   // see sub_render_gl.h; both under r->lock
    void            *change_ctx;
};

static GLuint compile_shader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);

    GLint status = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    if (!status) {
        char buf[512];
        glGetShaderInfoLog(shader, sizeof(buf), NULL, buf);
        serprintf("Shader compile error: %s\n", buf);
    }
    return shader;
}

static GLuint create_program(const char *vertex_src, const char *fragment_src) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_src);
    GLuint program = glCreateProgram();
    glAttachShader(program, vs);
    glAttachShader(program, fs);
    glLinkProgram(program);

    GLint status = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    if (!status) {
        char buf[512];
        glGetProgramInfoLog(program, sizeof(buf), NULL, buf);
        serprintf("Program link error: %s\n", buf);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    return program;
}

// Reports and clears pending GL errors, returning the first one. Bounded,
// because a lost context may keep reporting an error.
static GLenum subgl_take_errors(const char *where) {
    GLenum first = GL_NO_ERROR;
    for (int i = 0; i < 8; i++) {
        GLenum err = glGetError();
        if (err == GL_NO_ERROR)
            break;
        if (first == GL_NO_ERROR)
            first = err;
        DBG serprintf("NovaSubGL: GL error 0x%x %s\n", err, where);
    }
    return first;
}

// Only surface/window errors permit retry, and only on a replacement window.
// Initialization failures, context loss and other EGL errors remain fatal for
// this renderer. Capture the error before another EGL operation can obscure it.
static int subgl_check_egl(EGLBoolean result, const char *operation, int *context_usable) {
    if (result == EGL_TRUE)
        return 1;
    EGLint error = eglGetError();
    serprintf("NovaSubGL: EGL %s failed error=0x%x\n", operation, error);
    if (context_usable && error != EGL_BAD_SURFACE && error != EGL_BAD_NATIVE_WINDOW
        && error != EGL_BAD_CURRENT_SURFACE)
        *context_usable = 0;
    return 0;
}

// Called only with a usable current context, after submission or after a
// successful bind to a replacement surface following failed submission.
static void subgl_release_textures(GLuint **textures, size_t *count) {
    if (*count) {
        glBindTexture(GL_TEXTURE_2D, 0);
        for (size_t i = 0; i < *count; i++)
            glDeleteTextures(1, &(*textures)[i]);
        subgl_take_errors("after subtitle texture cleanup");
    }
    free(*textures);
    *textures = NULL;
    *count = 0;
}

static void* egl_render_thread(void* arg) {
    SUB_RENDERER *r = (SUB_RENDERER*)arg;

    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    int initialized = 0;
    if (subgl_check_egl(display != EGL_NO_DISPLAY, "eglGetDisplay", NULL))
        initialized = subgl_check_egl(eglInitialize(display, NULL, NULL), "eglInitialize", NULL);
    int egl_ready = initialized;
    int context_current = 0;

    const EGLint attribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_BLUE_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig config = NULL;
    EGLint numConfigs = 0;
    if (egl_ready) {
        egl_ready = subgl_check_egl(eglChooseConfig(display, attribs, &config, 1, &numConfigs),
                                    "eglChooseConfig", NULL);
        if (egl_ready && numConfigs == 0)
            serprintf("NovaSubGL: EGL configuration has no matches\n");
        egl_ready = egl_ready && numConfigs > 0;
    }

    const EGLint context_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext context = EGL_NO_CONTEXT;
    if (egl_ready) {
        context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attribs);
        egl_ready = subgl_check_egl(context != EGL_NO_CONTEXT, "eglCreateContext", NULL);
    }
    int context_usable = egl_ready;
    // Preserve textures after a failed swap until a successful replacement
    // binding permits deletion. If no recovery occurs, context destruction
    // reclaims them. Continue publishing CPU/3D frames while EGL is offline.
    GLuint *frame_textures = NULL;
    size_t texture_count = 0;

    EGLSurface surface = EGL_NO_SURFACE;
    // Last frame_generation announced through change_cb. UINT64_MAX = "never": generations
    // never reach it, so the first paused pass with a callback set always announces once.
    uint64_t notified_generation = UINT64_MAX;
    ANativeWindow *current_window = NULL;
    int resize_redraw = 0;

    while (1) {
        // 1. Sample the generation counter BEFORE doing any work
        uint64_t loop_generation = 0;
        if (r->engine) {
            loop_generation = sub_engine_get_generation((SUB_ENGINE*)r->engine);
        }

        int is_resize_retry = resize_redraw;
        int needs_redraw = resize_redraw;
        resize_redraw = 0;

        pthread_mutex_lock(&r->lock);
        if (!r->running) {
            pthread_mutex_unlock(&r->lock);
            break;
        }

        // 2. Safely acquire our own strong reference to the window
        ANativeWindow *target_window = r->window;
        if (target_window) {
            ANativeWindow_acquire(target_window);
        }
        pthread_mutex_unlock(&r->lock);

        // --- CLEAN EGL SURFACE CREATION ---
        if (target_window != current_window) {
            if (surface != EGL_NO_SURFACE) {
                if (!subgl_check_egl(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                                                   EGL_NO_CONTEXT), "eglMakeCurrent(detach)", &context_usable))
                    egl_ready = 0;
                context_current = 0;
                if (!subgl_check_egl(eglDestroySurface(display, surface), "eglDestroySurface", &context_usable))
                    egl_ready = 0;
                surface = EGL_NO_SURFACE;
            }

            if (current_window) ANativeWindow_release(current_window);
            current_window = target_window; // Transfer ownership

            // Retry only when the window changes; never spin on a failed one.
            egl_ready = context_usable;
            if (current_window && egl_ready) {
                surface = eglCreateWindowSurface(display, config, current_window, NULL);
                egl_ready = subgl_check_egl(surface != EGL_NO_SURFACE, "eglCreateWindowSurface", &context_usable);
                needs_redraw = 1;
                is_resize_retry = 0;
                if (egl_ready) {
                    context_current = subgl_check_egl(eglMakeCurrent(display, surface, surface, context),
                                                       "eglMakeCurrent(bind)", &context_usable);
                    egl_ready = context_current;
                }
                if (egl_ready) {
                    // The previous frame may still own textures from a failed
                    // swap. A successful bind makes their deletion safe again.
                    subgl_release_textures(&frame_textures, &texture_count);
                    egl_ready = subgl_check_egl(eglSwapInterval(display, 1), "eglSwapInterval", &context_usable);
                }
                if (egl_ready) {
                    if (r->gl_program == 0) {
                        const char* vs_src =
                        "attribute vec4 aPosition;\n"
                        "attribute vec2 aTexCoord;\n"
                        "varying vec2 vTexCoord;\n"
                        "void main() {\n"
                        "  gl_Position = aPosition;\n"
                        "  vTexCoord = aTexCoord;\n"
                        "}\n";

        const char* fs_src =
        "precision mediump float;\n"
        "varying vec2 vTexCoord;\n"
        "uniform sampler2D uTexture;\n"
        "void main() {\n"
        "  gl_FragColor = texture2D(uTexture, vTexCoord);\n"
        "}\n";

        r->gl_program = create_program(vs_src, fs_src);
        r->attrib_pos = glGetAttribLocation(r->gl_program, "aPosition");
        r->attrib_tex = glGetAttribLocation(r->gl_program, "aTexCoord");

        r->gl_max_texture_size = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &r->gl_max_texture_size);
        GLint linked = 0;
        if (r->gl_program != 0)
            glGetProgramiv(r->gl_program, GL_LINK_STATUS, &linked);
        if (!linked || r->attrib_pos < 0 || r->attrib_tex < 0 || r->gl_max_texture_size <= 0)
        DBG serprintf("NovaSubGL: renderer setup incomplete: program=%u linked=%d "
                      "attribs=%d,%d max_tex=%d\n",
                      r->gl_program, linked,
                      r->attrib_pos, r->attrib_tex, r->gl_max_texture_size);
        subgl_take_errors("during renderer setup");
                    }
                }
            }
        } else {
            // Unchanged, release the temporary check reference
            if (target_window) ANativeWindow_release(target_window);
        }

        // --- HYBRID FIX: ALWAYS POLL THE ENGINE ---
        // Even if the 3D Mode deactivated the GPU Surface, we MUST continue
        // to poll the clock so the memory frames update for the CPU Blender!
        //
        // Poll and publish are ONE step now, done inside the engine under the engine lock
        // (see sub_engine_poll_and_publish()): a frame rendered from track T can only ever be
        // installed while T is still the open track, because open_track()/close_track() swap
        // the backend and clear the renderer under that same lock. Nothing is handed back
        // across an unlocked gap for this thread to install later.
        int content_changed = 0;
        if (r->engine) {
            content_changed = sub_engine_poll_and_publish((SUB_ENGINE*)r->engine, r);
        }

        pthread_mutex_lock(&r->lock);
        if (r->pending_redraw) {
            r->pending_redraw = 0;
            needs_redraw = 1;
            is_resize_retry = 0;
        }
        if (content_changed) {
            needs_redraw = 1; // <--- 3. FORCE REDRAW ON NEW FRAME / CLEAR
            is_resize_retry = 0;
        }

        // This iteration's poll+publish (above) has now run and r->current_frame reflects
        // its result, so anything that was true when loop_generation was sampled at the top
        // of this iteration -- e.g. a style change whose force_wake() bump was already
        // visible at that point -- is guaranteed to be reflected here. Stamp and broadcast so
        // sub_render_gl_wait_for_generation() callers (the 3D pull path) can unblock.
        r->applied_generation = loop_generation;
        pthread_cond_broadcast(&r->frame_cond);

        // Snapshot for the content-changed notification below, taken in this same lock hold
        // as the poll's result so the generation announced is one this thread actually saw.
        uint64_t gen_now = r->frame_generation;
        sub_render_change_cb change_cb = r->change_cb;
        void *change_ctx = r->change_ctx;
        int mode_3d = (r->ui_mode != 0);

        const SUB_FRAME *frame_to_draw = r->current_frame;
        GLint attrib_pos = r->attrib_pos;
        GLint attrib_tex = r->attrib_tex;

        // We're about to use frame_to_draw's pixel data (glTexImage2D) after
        // unlocking below, in the branch where we actually draw. Take our own
        // reference to it now, under the lock, so another thread calling
        // sub_render_gl_clear()/close_track()/destroy() concurrently can't drop
        // this exact frame's refcount to zero and free() its rgba buffer out
        // from under us mid-upload. Matched by sub_engine_release_frame() right
        // after eglSwapBuffers() below, or immediately if we end up not drawing.
        int will_draw = egl_ready && context_current && (surface != EGL_NO_SURFACE) && needs_redraw;
        if (frame_to_draw && will_draw) {
            sub_frame_ref((SUB_FRAME *)frame_to_draw);
        }
        pthread_mutex_unlock(&r->lock);

        // --- CONTENT-CHANGED PUSH (3D path, paused only) -- see sub_render_gl.h ---
        // No lock held here. The paused check takes the engine lock, so it is only evaluated
        // once we already know there is something new to announce.
        if (change_cb && mode_3d && gen_now != notified_generation && r->engine &&
            sub_engine_is_paused((SUB_ENGINE*)r->engine)) {
            notified_generation = gen_now;
            change_cb(change_ctx);
        }

        // If EGL is offline (e.g. we are in 3D Canvas mode), sleep and skip drawing.
        // The Java onFrameAvailable() callback will extract frames via RAM instead.
        if (!egl_ready || !context_current || surface == EGL_NO_SURFACE) {
            // will_draw was false in this branch, so no ref was taken -- nothing to release.
            if (r->engine) {
                sub_engine_wait_event((SUB_ENGINE*)r->engine, loop_generation);
            } else {
                usleep(16000); // Fallback if engine isn't attached yet
            }
            continue;
        }

        // --- 4. THE GL BYPASS ---
        // If the surface didn't change and the frame didn't change, skip the GPU!
        if (!needs_redraw) {
            // will_draw was false in this branch too -- no ref was taken.
            if (r->engine) {
                // Pass the generation counter so we don't drop wakes
                sub_engine_wait_event((SUB_ENGINE*)r->engine, loop_generation);
            } else {
                usleep(16000); // Fallback if engine isn't attached yet
            }
            continue;
        }

        // Query the actual buffer size on the EGL thread for every redraw.
        // Java's requested layout and the frame's canvas can differ while a
        // resize is taking effect. Normalized vertices still cover the buffer;
        // never feed the buffer dimensions back into the requested layout size.
        EGLint buffer_w = 0, buffer_h = 0;
        int width_ok = subgl_check_egl(eglQuerySurface(display, surface, EGL_WIDTH, &buffer_w),
                                       "eglQuerySurface(width)", &context_usable);
        int height_ok = subgl_check_egl(eglQuerySurface(display, surface, EGL_HEIGHT, &buffer_h),
                                        "eglQuerySurface(height)", &context_usable);
        if (!width_ok || !height_ok) {
            egl_ready = 0;
            goto release_frame;
        }
        if (buffer_w <= 0 || buffer_h <= 0) {
            DBG serprintf("NovaSubGL: skip redraw: empty EGL buffer\n");
            goto release_frame;
        }

        // --- NATIVE 2D OPENGL RENDERING ---
        glViewport(0, 0, buffer_w, buffer_h);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        if (frame_to_draw && frame_to_draw->events
            && r->gl_program != 0
            && attrib_pos != -1 && attrib_tex != -1) {

            // Never redefine a texture already used by a draw. Retain every
            // bitmap's own object through this frame's submission.
            size_t bitmap_count = 0;
            for (const SUB_EVENT *ev = frame_to_draw->events; ev; ev = ev->next) {
                if (ev->kind == SUB_EVENT_BITMAP)
                    bitmap_count++;
            }
            if (bitmap_count) {
                if (frame_textures)
                    subgl_release_textures(&frame_textures, &texture_count);
                frame_textures = calloc(bitmap_count, sizeof(*frame_textures));
                if (!frame_textures) {
                    DBG serprintf("NovaSubGL: skip frame: texture list allocation failed (%zu bitmaps)\n",
                                  bitmap_count);
                    goto release_frame;
                }
            }
            glUseProgram(r->gl_program);
            glEnable(GL_BLEND);
            // Textures contain straight RGBA. Accumulate premultiplied RGB and source-over
            // alpha in the transparent overlay that Android composites over the video.
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        int event_index = 0;
        for (SUB_EVENT *ev = frame_to_draw->events; ev; ev = ev->next, event_index++) {
            if (ev->kind == SUB_EVENT_BITMAP) {
                GLint max_texture_size = r->gl_max_texture_size;
                if (ev->w <= 0 || ev->h <= 0 || !ev->data.bitmap.rgba
                    || (max_texture_size > 0
                        && (ev->w > max_texture_size || ev->h > max_texture_size))) {
                    DBG serprintf("NovaSubGL: skip bitmap %dx%d rgba=%d max_tex=%d\n", ev->w, ev->h,
                                  ev->data.bitmap.rgba != NULL, max_texture_size);
                    continue;
                }
                // GL errors stay pending until queried: clear older ones so a
                // failure below is attributed to the texture upload itself.
                subgl_take_errors("before subtitle texture upload");
                GLuint texture = 0;
                glGenTextures(1, &texture);
                GLenum allocation_error = subgl_take_errors("after subtitle texture allocation");
                // Retain even a nonzero name returned alongside an error so it
                // is released with the other objects after submission.
                if (texture != 0)
                    frame_textures[texture_count++] = texture;
                if (texture == 0 || allocation_error != GL_NO_ERROR) {
                    DBG serprintf("NovaSubGL: skip bitmap event=%d: texture allocation failed error=0x%x\n",
                                  event_index, allocation_error);
                    continue;
                }
                glBindTexture(GL_TEXTURE_2D, texture);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                             ev->w, ev->h, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE,
                             ev->data.bitmap.rgba);
                if (subgl_take_errors("after subtitle texture upload") != GL_NO_ERROR) {
                    continue;
                }

                float x1, y1, x2, y2;
                if (frame_to_draw->gfx_stream_w > 0 && frame_to_draw->gfx_stream_h > 0) {
                    // GFX (PGS/VobSub) frame: placement is decided by gfx_map_to_canvas() (gfx_layout.h).
                    float box_x, box_y, box_w, box_h, unused_sx, unused_sy;
                    gfx_map_to_canvas(frame_to_draw, ev, &box_x, &box_y, &box_w, &box_h,
                                      &unused_sx, &unused_sy);

                    x1 = (box_x / (float)frame_to_draw->video_w) * 2.0f - 1.0f;
                    y1 = 1.0f - (box_y / (float)frame_to_draw->video_h) * 2.0f;
                    x2 = ((box_x + box_w) / (float)frame_to_draw->video_w) * 2.0f - 1.0f;
                    y2 = 1.0f - ((box_y + box_h) / (float)frame_to_draw->video_h) * 2.0f;
                } else {
                    // SSA/SRT frame: already positioned in the frame's own video_w x
                    // video_h (canvas) space by libass -- unchanged from before this fix.
                    x1 = (ev->x / (float)frame_to_draw->video_w) * 2.0f - 1.0f;
                    y1 = 1.0f - (ev->y / (float)frame_to_draw->video_h) * 2.0f;
                    x2 = ((ev->x + ev->w) / (float)frame_to_draw->video_w) * 2.0f - 1.0f;
                    y2 = 1.0f - ((ev->y + ev->h) / (float)frame_to_draw->video_h) * 2.0f;
                }

                GLfloat vertices[] = {
                    x1, y2, 0.0f,  0.0f, 1.0f,
                    x2, y2, 0.0f,  1.0f, 1.0f,
                    x1, y1, 0.0f,  0.0f, 0.0f,
                    x2, y1, 0.0f,  1.0f, 0.0f
                };

                glVertexAttribPointer(attrib_pos, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), vertices);
                glVertexAttribPointer(attrib_tex, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), vertices + 3);

                glEnableVertexAttribArray(attrib_pos);
                glEnableVertexAttribArray(attrib_tex);

                GLenum before_draw = subgl_take_errors("before subtitle draw");
                if (before_draw == GL_NO_ERROR) {
                    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                    subgl_take_errors("after subtitle draw");
                } else {
                    DBG serprintf("NovaSubGL: skip draw: preceding GL error\n");
                }

                glDisableVertexAttribArray(attrib_pos);
                glDisableVertexAttribArray(attrib_tex);
            }
        }
        glDisable(GL_BLEND);
            }

        if (!subgl_check_egl(eglSwapBuffers(display, surface), "eglSwapBuffers", &context_usable)) {
            egl_ready = 0;
        } else {
            subgl_release_textures(&frame_textures, &texture_count);
            // Some EGL implementations apply window resizing during the swap.
            // Repaint once at the new size even if playback is paused and the
            // subtitle does not change. Bound this retry to avoid spinning if
            // dimensions keep changing; subsequent resize events still redraw.
            EGLint swapped_w = 0, swapped_h = 0;
            int swapped_width_ok = subgl_check_egl(
                eglQuerySurface(display, surface, EGL_WIDTH, &swapped_w),
                "eglQuerySurface(width after swap)", &context_usable);
            int swapped_height_ok = subgl_check_egl(
                eglQuerySurface(display, surface, EGL_HEIGHT, &swapped_h),
                "eglQuerySurface(height after swap)", &context_usable);
            if (!swapped_width_ok || !swapped_height_ok) {
                egl_ready = 0;
            } else if (!is_resize_retry && swapped_w > 0 && swapped_h > 0
                       && (swapped_w != buffer_w || swapped_h != buffer_h)) {
                resize_redraw = 1;
            }
        }

release_frame:
        // Swap submits work; GL defers reclamation until pending draws finish.
        // After an EGL failure, retain the names until recovery or destruction.
        if (egl_ready && context_current)
            subgl_release_textures(&frame_textures, &texture_count);

        // Done reading frame_to_draw's pixels -- release the pin taken above.
        if (frame_to_draw && will_draw) {
            sub_engine_release_frame((SUB_ENGINE*)r->engine, (SUB_FRAME*)frame_to_draw);
        }

    }

    if (surface != EGL_NO_SURFACE) {
        // Delete GL resources while this thread still has a current context.
        if (egl_ready && context_current && r->gl_program != 0) {
            glDeleteProgram(r->gl_program);
        }
        subgl_check_egl(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT),
                        "eglMakeCurrent(shutdown)", NULL);
        subgl_check_egl(eglDestroySurface(display, surface), "eglDestroySurface(shutdown)", NULL);
    }
    if (current_window) {
        ANativeWindow_release(current_window);   // NEW
    }
    free(frame_textures);  // Any remaining GL objects belong to the context below.
    // With no attached surface, destroying the unshared context releases its
    // remaining objects without issuing GL calls on a non-current context.
    if (context != EGL_NO_CONTEXT)
        subgl_check_egl(eglDestroyContext(display, context), "eglDestroyContext", NULL);
    if (initialized)
        subgl_check_egl(eglTerminate(display), "eglTerminate", NULL);
    return NULL;
}

void sub_render_gl_set_change_callback(SUB_RENDERER *r, sub_render_change_cb cb, void *ctx) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->change_cb  = cb;
    r->change_ctx = ctx;
    pthread_mutex_unlock(&r->lock);
}

void *sub_render_gl_get_change_ctx(SUB_RENDERER *r) {
    if (!r) return NULL;
    pthread_mutex_lock(&r->lock);
    void *ctx = r->change_ctx;
    pthread_mutex_unlock(&r->lock);
    return ctx;
}

SUB_RENDERER *sub_render_gl_create(void *engine) {
    SUB_RENDERER *r = calloc(1, sizeof(SUB_RENDERER));
    pthread_mutex_init(&r->lock, NULL);
    pthread_cond_init(&r->frame_cond, NULL);
    r->running    = 1;
    r->attrib_pos = -1;
    r->attrib_tex = -1;
    // Assign BEFORE pthread_create(): the render thread's loop reads
    // r->engine without the lock (it's only ever unlocked-read there, and
    // this is the only write, so this ordering is what actually makes that
    // safe). Passing it in up front means the thread's first iteration
    // already observes the real pointer instead of racing a later write.
    r->engine = engine;
    pthread_create(&r->thread, NULL, egl_render_thread, r);
    return r;
}

void sub_render_gl_destroy(SUB_RENDERER *r) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->running = 0;
    // Grab and null any frame that poll_frame() may have installed between
    // the last sub_render_gl_clear() call and now. The render thread is still
    // running at this point (pthread_join not called yet), so we must hold
    // the lock while stealing the pointer. After join the thread is dead and
    // cannot install a new frame, so no further lock is needed for the free.
    SUB_FRAME *leftover = (SUB_FRAME *)r->current_frame;
    r->current_frame = NULL;
    pthread_mutex_unlock(&r->lock);
    // WAKE THE THREAD SO IT CAN EXIT!
    if (r->engine) {
        sub_engine_force_wake((SUB_ENGINE*)r->engine);
    }
    pthread_join(r->thread, NULL);
    // The engine is already destroyed by this point (sub_engine_destroy calls
    // close_track then destroy_renderer), so use the bare global free —
    // no backend vtable to route through.
    if (leftover) sub_engine_free_frame(leftover);
    pthread_mutex_destroy(&r->lock);
    pthread_cond_destroy(&r->frame_cond);
    free(r);
}

void sub_render_gl_attach_surface(SUB_RENDERER *r, ANativeWindow *window) {
    pthread_mutex_lock(&r->lock);
    if (r->window) {
        ANativeWindow_release(r->window);
    }
    r->window = window;
    if (r->window) {
        ANativeWindow_acquire(r->window);
    }
    pthread_mutex_unlock(&r->lock);
    if (r->engine) {
        sub_engine_force_wake((SUB_ENGINE*)r->engine);   // NEW
    }
}

void sub_render_gl_detach_surface(SUB_RENDERER *r) {
    sub_render_gl_attach_surface(r, NULL);
}

void sub_render_gl_resize(SUB_RENDERER *r, int width, int height) {
    // TextureView/EGL owns buffer sizing; the engine owns subtitle layout.
    // Keep this notification to repaint unchanged or paused subtitles on resize.
    (void)width;
    (void)height;
    sub_render_gl_invalidate_cache(r);
}

void sub_render_gl_set_ui_mode(SUB_RENDERER *r, int mode) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->ui_mode = mode;
    pthread_mutex_unlock(&r->lock);
}

uint64_t sub_render_gl_get_frame_generation(SUB_RENDERER *r) {
    if (!r) return 0;
    pthread_mutex_lock(&r->lock);
    uint64_t gen = r->frame_generation;
    pthread_mutex_unlock(&r->lock);
    return gen;
}

// ---------------------------------------------------------------------------------------
// Publication. The ONLY two ways current_frame changes are sub_render_gl_publish() and
// sub_render_gl_clear_nowake() below, and both are called with the ENGINE lock held --
// the same lock hold that renders from / swaps / closes the backend. Lock order is always
// engine -> renderer; nothing that holds r->lock may ever take the engine lock.
// ---------------------------------------------------------------------------------------

// Takes ownership of `frame` (the reference render_at() handed back), which may be NULL.
// Returns 1 if visible content changed. Classifies the backend's answer explicitly:
//   NULL                          -> UNCHANGED: nothing new; current content stays valid.
//   same object as current        -> UNCHANGED (previous behaviour; see note below).
//   no events, nothing showing    -> UNCHANGED: "clear" of an already-clear screen is not news.
//   no events, something showing  -> CLEAR:     install the empty frame, bump generation.
//   anything else                 -> NEW FRAME: install it, bump generation.
// Frames displaced here are released AFTER r->lock is dropped (sub_frame_unref can free
// pixel buffers), but still under the engine lock -- brief, and nobody else can be waiting
// on r->lock for it: fill_bitmap() only holds r->lock long enough to pin+read.
//
// Note on the same-pointer case: if a backend's render_at() ever returns an already-owned
// cached frame WITH a fresh reference, that reference is dropped on the floor here exactly
// as it was before this change. That contract lives in the backends, not here.
int sub_render_gl_publish(SUB_RENDERER *r, SUB_FRAME *frame) {
    if (!r) return 0;
    SUB_FRAME *drop_old = NULL, *drop_new = NULL;
    int changed = 0;

    pthread_mutex_lock(&r->lock);
    SUB_FRAME *cur = (SUB_FRAME *)r->current_frame;
    if (!frame || frame == cur) {
        // UNCHANGED
    } else if (!frame->events && !(cur && cur->events)) {
        drop_new = frame;               // empty frame over an already-empty screen
    } else {
        drop_old = cur;                 // NEW FRAME, or CLEAR of visible content
        r->current_frame = frame;
        r->frame_generation++;
        changed = 1;
    }
    pthread_mutex_unlock(&r->lock);

    if (drop_old) sub_engine_release_frame((SUB_ENGINE*)r->engine, drop_old);
    if (drop_new) sub_engine_release_frame((SUB_ENGINE*)r->engine, drop_new);
    return changed;
}

// Drops whatever is showing. Caller MUST hold the engine lock, and is responsible for waking
// the render thread (broadcast_wake_locked) -- this deliberately does NOT call
// sub_engine_force_wake(), which would re-take the (non-recursive) engine lock.
// Bumps the generation iff something was actually showing, so a 3D-path puller sees
// "clear" as a real change, and a clear of an already-clear screen as nothing.
void sub_render_gl_clear_nowake(SUB_RENDERER *r) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    SUB_FRAME *to_free = (SUB_FRAME*)r->current_frame;
    r->current_frame = NULL;
    if (to_free) r->frame_generation++;
    r->pending_redraw = 1;
    pthread_mutex_unlock(&r->lock);

    if (to_free) {
        sub_engine_release_frame((SUB_ENGINE*)r->engine, to_free);
    }
}

// Public variant for callers that do NOT hold the engine lock.
void sub_render_gl_clear(SUB_RENDERER *r) {
    if (!r) return;
    sub_render_gl_clear_nowake(r);
    if (r->engine) {
        sub_engine_force_wake((SUB_ENGINE*)r->engine);
    }
}

void sub_render_gl_invalidate_cache(SUB_RENDERER *r) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->pending_redraw = 1;
    pthread_mutex_unlock(&r->lock);
    if (r->engine) {
        sub_engine_force_wake((SUB_ENGINE*)r->engine); // wake it if it's parked
    }
}

// Blocks the calling thread -- typically a JNI call arriving on the Java UI thread --
// until the render thread has completed a poll+store pass stamped with a
// loop_generation >= target_generation, or until timeout_ms elapses, whichever comes
// first. This is what closes the race in the 3D hybrid pull path: force_wake() only
// guarantees the render thread will eventually notice a style change, not that it
// already has by the time fill_bitmap() runs on another thread. Never blocks
// indefinitely -- a wedged or slow render thread just means the caller falls through
// and draws whatever's currently cached, rather than hanging the UI thread.
void sub_render_gl_wait_for_generation(SUB_RENDERER *r, uint64_t target_generation, int timeout_ms) {
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    if (r->applied_generation >= target_generation) {
        pthread_mutex_unlock(&r->lock);
        return;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    long long nsec = ts.tv_nsec + ((long long)timeout_ms * 1000000LL);
    ts.tv_sec += nsec / 1000000000LL;
    ts.tv_nsec = nsec % 1000000000LL;
    while (r->applied_generation < target_generation) {
        if (pthread_cond_timedwait(&r->frame_cond, &r->lock, &ts) != 0) {
            break; // timed out (or spurious wake past deadline) -- bail, don't hang the caller
        }
    }
    pthread_mutex_unlock(&r->lock);
}

// --- HYBRID 3D BRIDGE FAST CPU BLENDER ---

// Blends one frame's bitmap events into `pixels`. Pure function of its arguments: it reads
// only the frame, which the caller has pinned (sub_frame_ref), so it needs no renderer lock.
static void blend_frame(const SUB_FRAME *frame, void *pixels, int dst_w, int dst_h, int dst_stride) {
        SUB_EVENT *ev = frame->events;

        while (ev) {
            if (ev->kind == SUB_EVENT_BITMAP && ev->data.bitmap.rgba) {
                const uint8_t *src_rgba = ev->data.bitmap.rgba;

                int src_w = ev->w;
                int src_h = ev->h;
                int src_x = ev->x;
                int src_y = ev->y;

                if (frame->gfx_stream_w > 0 && frame->gfx_stream_h > 0) {
                    // GFX (PGS/VobSub) frame: src_x/y/w/h are in the subtitle stream's own
                    // coordinate frame (gfx_stream_w/h), not this destination bitmap's (dst_w/h here is the
                    // on-screen canvas size -- SubtitleEngine.draw3DSubtitlesInternal()
                    // sizes mSoftBitmap to viewWidth x viewHeight and reports that same
                    // size via nativeSurfaceChanged() before this runs). Map through the
                    // video's own on-screen box first, same transform as the GL path
                    // above. Nearest-neighbor sampling is a deliberate first pass -- fine
                    // for subtitle bitmaps, much cheaper than a proper filter for a CPU
                    // blend path.
                    // Same placement (incl. black-bar usage) as the GL path.
                    float fx, fy, fw, fh, scale_x, scale_y;
                    gfx_map_to_canvas(frame, ev, &fx, &fy, &fw, &fh, &scale_x, &scale_y);
                    int box_x0 = (int)fx;
                    int box_y0 = (int)fy;
                    int box_w  = (int)fw;
                    int box_h  = (int)fh;

                    for (int dy = 0; dy < box_h; dy++) {
                        int py = box_y0 + dy;
                        if (py < 0 || py >= dst_h) continue;
                        int sy = (int)(dy / scale_y);
                        if (sy < 0 || sy >= src_h) continue;

                        uint8_t *dst_row = (uint8_t *)pixels + (py * dst_stride);
                        const uint8_t *src_row = src_rgba + (sy * ev->data.bitmap.stride);

                        for (int dx = 0; dx < box_w; dx++) {
                            int px = box_x0 + dx;
                            if (px < 0 || px >= dst_w) continue;
                            int sx = (int)(dx / scale_x);
                            if (sx < 0 || sx >= src_w) continue;

                            uint8_t *dst_px = dst_row + (px * 4);
                            const uint8_t *src_px = src_row + (sx * 4);

                            uint8_t sa = src_px[3];
                            if (sa == 0) continue;

                            if (sa == 255 || dst_px[3] == 0) {
                                dst_px[0] = src_px[0]; dst_px[1] = src_px[1]; dst_px[2] = src_px[2]; dst_px[3] = sa;
                            } else {
                                uint8_t dr = dst_px[0], dg = dst_px[1], db = dst_px[2], da = dst_px[3];
                                int inv_sa = 255 - sa;
                                dst_px[0] = (src_px[0] * sa + dr * inv_sa) >> 8;
                                dst_px[1] = (src_px[1] * sa + dg * inv_sa) >> 8;
                                dst_px[2] = (src_px[2] * sa + db * inv_sa) >> 8;
                                dst_px[3] = sa + ((da * inv_sa) >> 8);
                            }
                        }
                    }
                } else {
                    // SSA/SRT frame: already positioned in canvas space, and dst_w/h here
                    // IS the canvas -- 1:1 pixel copy, unchanged from before this fix.
                    for (int y = 0; y < src_h; y++) {
                        int dy = src_y + y;
                        if (dy < 0 || dy >= dst_h) continue;

                        uint8_t *dst_row = (uint8_t *)pixels + (dy * dst_stride);
                        const uint8_t *src_row = src_rgba + (y * ev->data.bitmap.stride);

                        for (int x = 0; x < src_w; x++) {
                            int dx = src_x + x;
                            if (dx < 0 || dx >= dst_w) continue;

                            uint8_t *dst_px = dst_row + (dx * 4);
                            const uint8_t *src_px = src_row + (x * 4);

                            uint8_t sa = src_px[3];
                            if (sa == 0) continue;

                            if (sa == 255 || dst_px[3] == 0) {
                                dst_px[0] = src_px[0]; dst_px[1] = src_px[1]; dst_px[2] = src_px[2]; dst_px[3] = sa;
                            } else {
                                uint8_t dr = dst_px[0], dg = dst_px[1], db = dst_px[2], da = dst_px[3];
                                int inv_sa = 255 - sa;
                                dst_px[0] = (src_px[0] * sa + dr * inv_sa) >> 8;
                                dst_px[1] = (src_px[1] * sa + dg * inv_sa) >> 8;
                                dst_px[2] = (src_px[2] * sa + db * inv_sa) >> 8;
                                dst_px[3] = sa + ((da * inv_sa) >> 8);
                            }
                        }
                    }
                }
            }
            ev = ev->next;
        }
}

// Hands the 3D path exactly one of four answers about "what should be on screen", together
// with the generation that answer belongs to:
//
//   SUB_FILL_UNCHANGED  generation == last_generation (and !force): what the caller last
//                       posted is still right. `pixels` is untouched.
//   SUB_FILL_CLEAR      nothing should be showing (no frame, or an empty one). `pixels` is
//                       untouched -- the caller clears its own surface; this is NOT an error
//                       and NOT "unchanged".
//   SUB_FILL_FRAME      `pixels` was cleared and the frame blended into it.
//   SUB_FILL_ERROR      bad arguments; nothing was decided, so the caller must not record
//                       *out_generation as posted.
//
// *out_generation is written for every non-ERROR result and is the generation of the exact
// frame (or absence of one) this call decided on: the frame pointer, its generation and the
// pin on it are all taken in ONE critical section. The blend then runs outside the lock on
// the pinned frame -- frames are immutable once published, which is the same assumption the
// GL thread already relies on for glTexImage2D -- so a long blend can't stall publication
// (which now happens under the engine lock and would otherwise stall feed()). A frame swap
// or track close landing mid-blend just means the NEXT call sees a newer generation and
// answers CLEAR/FRAME; the caller has recorded the generation of what it actually posted.
//
// last_generation: pass UINT64_MAX (Java: -1) for "I have posted nothing valid" -- a generation
// never reaches it. force: skip the UNCHANGED shortcut (style-change redraws, where pixels
// differ even if the frame identity does not).
SUB_FILL_RESULT sub_render_gl_fill_bitmap(SUB_RENDERER *r, void *pixels, int dst_w, int dst_h, int dst_stride,
                                          uint64_t last_generation, int force, uint64_t *out_generation) {
    if (!r || !pixels || !out_generation || dst_w <= 0 || dst_h <= 0) return SUB_FILL_ERROR;

    pthread_mutex_lock(&r->lock);
    uint64_t gen = r->frame_generation;
    if (!force && gen == last_generation) {
        *out_generation = gen;
        pthread_mutex_unlock(&r->lock);
        return SUB_FILL_UNCHANGED;
    }
    SUB_FRAME *frame = (SUB_FRAME *)r->current_frame;
    int has_subs = (frame && frame->events) ? 1 : 0;
    if (has_subs) sub_frame_ref(frame);
    *out_generation = gen;
    pthread_mutex_unlock(&r->lock);

    if (!has_subs) return SUB_FILL_CLEAR;

    memset(pixels, 0, (size_t)dst_stride * (size_t)dst_h);
    blend_frame(frame, pixels, dst_w, dst_h, dst_stride);
    sub_engine_release_frame((SUB_ENGINE*)r->engine, frame);
    return SUB_FILL_FRAME;
}
