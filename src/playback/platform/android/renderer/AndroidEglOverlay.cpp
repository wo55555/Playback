#include "playback/platform/android/renderer/AndroidEglOverlay.h"

#include "playback/core/ui/DisplayMetrics.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/core/ui/InputModeTracker.h"
#include "playback/core/ui/UiMetrics.h"
#include "playback/editor/graphics/RendererLifecycle.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/platform/android/AndroidJniBridge.h"
#include "playback/platform/android/input/AndroidInputBridge.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/ui/foundation/Context.h"
#include "playback/ui/foundation/UiFontLoader.h"
#include "playback/utils/Log.h"
#include "playback/visuals/ReplayThumbnail.h"

#include "imgui.h"
#if __has_include("imgui_impl_opengl3.h")
#include "imgui_impl_opengl3.h"
#elif __has_include("backends/imgui_impl_opengl3.h")
#include "backends/imgui_impl_opengl3.h"
#else
#error "imgui_impl_opengl3.h not found in include paths"
#endif

#if defined(__ANDROID__)
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <jni.h>
#endif

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/Input.hpp>
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace playback::platform::android {

namespace {

using EglSwapBuffersFn = unsigned int (*)(void*, void*);

// The runtime hands the singleton a one-shot request, possibly from a non-GL thread.
std::atomic<bool> gExportFboReleasePending{false};

#if defined(__ANDROID__)
struct RetiredFbo {
    EGLContext owner;
    GLuint     fbo, texture, renderbuffer;

    void destroy() const {
        if (fbo) glDeleteFramebuffers(1, &fbo);
        if (texture) glDeleteTextures(1, &texture);
        if (renderbuffer) glDeleteRenderbuffers(1, &renderbuffer);
    }
};

// Access only under the backend claim. A different draw context may take over before the owner swaps again.
auto& retiredFbos() {
    static auto* const retired = new std::vector<RetiredFbo>;
    return *retired;
}

void releaseRetiredFbos(EGLContext current) {
    std::erase_if(retiredFbos(), [current](RetiredFbo const& target) {
        if (target.owner != current) return false;
        target.destroy();
        return true;
    });
}
#endif

inline void* loadOrigPtr(void* const& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    return __atomic_load_n(&slot, __ATOMIC_ACQUIRE);
#else
    return slot;
#endif
}

inline void clearOrigPtr(void*& slot) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    __atomic_store_n(&slot, nullptr, __ATOMIC_RELEASE);
#else
    slot = nullptr;
#endif
}

#if defined(__ANDROID__)
// The GLES backend has no context-loss API. Invalidate only its GL names, then let
// normal Shutdown destroy the backend (including its private ImVector scratch buffer).
void abandonImGuiGlObjects() {
    static_assert(IMGUI_VERSION_NUM == 19270, "Recheck imgui_impl_opengl3.cpp before updating ImGui");
    // Prefix of ImGui_ImplOpenGL3_Data in the pinned backend. Use byte offsets, not an aliased object.
    struct GlBackendPrefix {
        GLuint glVersion;
        char   glslVersionString[32];
        bool   es2, es3, compat;
        GLint  profileMask, maxTextureSize;
        GLuint shader;
        GLint  textureLocation, projectionLocation;
        GLuint positionLocation, uvLocation, colorLocation;
        GLuint vbo, elements;
    };
    auto* data = static_cast<unsigned char*>(ImGui::GetIO().BackendRendererUserData);
    std::memset(data + offsetof(GlBackendPrefix, shader), 0, sizeof(GLuint));
    std::memset(data + offsetof(GlBackendPrefix, vbo), 0, sizeof(GLuint));
    std::memset(data + offsetof(GlBackendPrefix, elements), 0, sizeof(GLuint));

    // Shutdown calls glDeleteTextures even for invalid IDs. Empty its non-owning list;
    // the atlas still owns the descriptors and will release them with the context.
    auto& textures = ImGui::GetPlatformIO().Textures;
    for (auto* texture : textures) {
        if (texture->RefCount != 1) continue;
        texture->SetTexID(ImTextureID_Invalid);
        texture->SetStatus(ImTextureStatus_Destroyed);
    }
    textures.clear();
}

void* resolveSymbol(char const* name, std::initializer_list<char const*> fallbackLibs) {
    if (void* sym = ::dlsym(RTLD_DEFAULT, name)) {
        return sym;
    }
    for (char const* libName : fallbackLibs) {
        if (void* handle = ::dlopen(libName, RTLD_NOLOAD | RTLD_NOW)) {
            void* sym = ::dlsym(handle, name);
            ::dlclose(handle);
            if (sym) return sym;
        }
    }
    return nullptr;
}

struct JniLocalRef {
    JNIEnv* env{nullptr};
    jobject obj{nullptr};
    JniLocalRef(JNIEnv* e, jobject o) noexcept : env(e), obj(o) {}
    ~JniLocalRef() {
        if (env && obj) {
            env->DeleteLocalRef(obj);
        }
    }
    JniLocalRef(JniLocalRef const&)            = delete;
    JniLocalRef& operator=(JniLocalRef const&) = delete;
};

struct AndroidWindowMetricsSnapshot {
    float                    density{0.0f};
    float                    fontScale{1.0f};
    bool                     hasSafeArea{false};
    core::ui::SafeAreaInsets safeArea{};
};

[[nodiscard]] AndroidWindowMetricsSnapshot queryAndroidWindowMetrics(void* preferredVm) noexcept {
    AndroidWindowMetricsSnapshot snapshot{};

    auto* vm = static_cast<JavaVM*>(preferredVm);
    if (!vm) {
        using GetCreatedJavaVMsFn = jint (*)(JavaVM**, jsize, jsize*);
        auto getCreatedJavaVMs    = reinterpret_cast<GetCreatedJavaVMsFn>(
            resolveSymbol("JNI_GetCreatedJavaVMs", {"libnativehelper.so", "libart.so"})
        );
        jsize vmCount = 0;
        if (!getCreatedJavaVMs || getCreatedJavaVMs(&vm, 1, &vmCount) != JNI_OK || vmCount <= 0 || !vm) {
            return snapshot;
        }
    }

    JNIEnv*    env          = nullptr;
    bool       attachedHere = false;
    jint const envStatus    = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (envStatus == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK || !env) {
            return snapshot;
        }
        attachedHere = true;
    } else if (envStatus != JNI_OK || !env) {
        return snapshot;
    }

    struct DetachGuard {
        JavaVM* vm{nullptr};
        bool    attached{false};
        ~DetachGuard() {
            if (attached && vm) {
                vm->DetachCurrentThread();
            }
        }
    } detachGuard{vm, attachedHere};

    auto clearException = [&]() noexcept {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return true;
        }
        return false;
    };

    if (clearException()) {
        return snapshot;
    }

    jobject resourcesObj      = nullptr;
    jobject activityThreadObj = nullptr;

    // Query Application/Context Resources & ActivityThread via ActivityThread.
    jclass      activityThreadCls = env->FindClass("android/app/ActivityThread");
    JniLocalRef atClsRef{env, activityThreadCls};
    bool const  hasActivityThreadCls = !clearException() && activityThreadCls != nullptr;

    if (hasActivityThreadCls) {
        jmethodID const currentAtMid =
            env->GetStaticMethodID(activityThreadCls, "currentActivityThread", "()Landroid/app/ActivityThread;");
        if (!clearException() && currentAtMid) {
            activityThreadObj = env->CallStaticObjectMethod(activityThreadCls, currentAtMid);
            if (clearException()) {
                if (activityThreadObj) env->DeleteLocalRef(activityThreadObj);
                activityThreadObj = nullptr;
            }
        }

        jmethodID const currentAppMid =
            env->GetStaticMethodID(activityThreadCls, "currentApplication", "()Landroid/app/Application;");
        if (!clearException() && currentAppMid) {
            jobject     appObj = env->CallStaticObjectMethod(activityThreadCls, currentAppMid);
            JniLocalRef appRef{env, appObj};
            if (!clearException() && appObj) {
                jclass      contextCls = env->FindClass("android/content/Context");
                JniLocalRef ctxClsRef{env, contextCls};
                if (!clearException() && contextCls) {
                    jmethodID const getResourcesMid =
                        env->GetMethodID(contextCls, "getResources", "()Landroid/content/res/Resources;");
                    if (!clearException() && getResourcesMid) {
                        resourcesObj = env->CallObjectMethod(appObj, getResourcesMid);
                        if (clearException()) {
                            if (resourcesObj) env->DeleteLocalRef(resourcesObj);
                            resourcesObj = nullptr;
                        }
                    }
                }
            }
        }
    }
    JniLocalRef atObjRef{env, activityThreadObj};

    jclass      resourcesCls = env->FindClass("android/content/res/Resources");
    JniLocalRef resClsRef{env, resourcesCls};
    if (!clearException() && resourcesCls) {
        if (!resourcesObj) {
            jmethodID const getSystemMid =
                env->GetStaticMethodID(resourcesCls, "getSystem", "()Landroid/content/res/Resources;");
            if (!clearException() && getSystemMid) {
                resourcesObj = env->CallStaticObjectMethod(resourcesCls, getSystemMid);
                if (clearException()) {
                    if (resourcesObj) env->DeleteLocalRef(resourcesObj);
                    resourcesObj = nullptr;
                }
            }
        }
        JniLocalRef resObjRef{env, resourcesObj};
        if (resourcesObj) {
            jmethodID const getMetricsMid =
                env->GetMethodID(resourcesCls, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;");
            if (!clearException() && getMetricsMid) {
                jobject     metricsObj = env->CallObjectMethod(resourcesObj, getMetricsMid);
                JniLocalRef metricsObjRef{env, metricsObj};
                if (!clearException() && metricsObj) {
                    jclass      metricsCls = env->FindClass("android/util/DisplayMetrics");
                    JniLocalRef metricsClsRef{env, metricsCls};
                    if (!clearException() && metricsCls) {
                        jfieldID const densityFid = env->GetFieldID(metricsCls, "density", "F");
                        if (!clearException() && densityFid) {
                            jfloat const density = env->GetFloatField(metricsObj, densityFid);
                            if (!clearException() && std::isfinite(density) && density > 0.0f) {
                                snapshot.density = static_cast<float>(density);
                            }
                        }
                        jfieldID const scaledDensityFid = env->GetFieldID(metricsCls, "scaledDensity", "F");
                        if (!clearException() && scaledDensityFid) {
                            jfloat const scaledDensity = env->GetFloatField(metricsObj, scaledDensityFid);
                            if (!clearException() && snapshot.density > 0.0f && std::isfinite(scaledDensity)
                                && scaledDensity > 0.0f) {
                                snapshot.fontScale =
                                    std::clamp(static_cast<float>(scaledDensity) / snapshot.density, 0.85f, 1.5f);
                            }
                        }
                    }
                }
            }
        }
    } else if (resourcesObj) {
        env->DeleteLocalRef(resourcesObj);
        resourcesObj = nullptr;
    }

    // Query DisplayCutout + visible systemBars WindowInsets from the active Activity.
    if (hasActivityThreadCls && activityThreadObj) {
        jfieldID activitiesFid = env->GetFieldID(activityThreadCls, "mActivities", "Landroid/util/ArrayMap;");
        if (clearException() || !activitiesFid) {
            activitiesFid = env->GetFieldID(activityThreadCls, "mActivities", "Ljava/util/Map;");
            if (clearException()) {
                activitiesFid = nullptr;
            }
        }

        jobject     activitiesMap = activitiesFid ? env->GetObjectField(activityThreadObj, activitiesFid) : nullptr;
        JniLocalRef activitiesMapRef{env, activitiesMap};
        if (!clearException() && activitiesMap) {
            jclass          mapCls = env->FindClass("java/util/Map");
            JniLocalRef     mapClsRef{env, mapCls};
            jmethodID const valuesMid = (!clearException() && mapCls)
                                          ? env->GetMethodID(mapCls, "values", "()Ljava/util/Collection;")
                                          : nullptr;
            jobject         valuesCol =
                (!clearException() && valuesMid) ? env->CallObjectMethod(activitiesMap, valuesMid) : nullptr;
            JniLocalRef valuesColRef{env, valuesCol};

            if (!clearException() && valuesCol) {
                jclass          colCls = env->FindClass("java/util/Collection");
                JniLocalRef     colClsRef{env, colCls};
                jmethodID const toArrayMid = (!clearException() && colCls)
                                               ? env->GetMethodID(colCls, "toArray", "()[Ljava/lang/Object;")
                                               : nullptr;
                auto            recordsArr = (!clearException() && toArrayMid)
                                               ? static_cast<jobjectArray>(env->CallObjectMethod(valuesCol, toArrayMid))
                                               : nullptr;
                JniLocalRef     recordsArrRef{env, recordsArr};

                if (!clearException() && recordsArr) {
                    jsize const recordCount = env->GetArrayLength(recordsArr);
                    if (!clearException() && recordCount > 0) {
                        jobject     activeActivity   = nullptr;
                        jobject     fallbackActivity = nullptr;
                        jclass      recordCls = env->FindClass("android/app/ActivityThread$ActivityClientRecord");
                        JniLocalRef recordClsRef{env, recordCls};
                        if (!clearException() && recordCls) {
                            jfieldID const activityFid =
                                env->GetFieldID(recordCls, "activity", "Landroid/app/Activity;");
                            bool const     hasActivityFid = !clearException() && activityFid != nullptr;
                            jfieldID const pausedFid      = env->GetFieldID(recordCls, "paused", "Z");
                            bool const     hasPausedFid   = !clearException() && pausedFid != nullptr;

                            if (hasActivityFid) {
                                for (jsize i = 0; i < recordCount; ++i) {
                                    jobject     rec = env->GetObjectArrayElement(recordsArr, i);
                                    JniLocalRef recRef{env, rec};
                                    if (clearException() || !rec) {
                                        continue;
                                    }
                                    jobject act = env->GetObjectField(rec, activityFid);
                                    if (clearException() || !act) {
                                        if (act) env->DeleteLocalRef(act);
                                        continue;
                                    }
                                    bool isPaused = false;
                                    if (hasPausedFid) {
                                        jboolean const pausedVal = env->GetBooleanField(rec, pausedFid);
                                        if (!clearException()) {
                                            isPaused = (pausedVal == JNI_TRUE);
                                        }
                                    }
                                    if (!isPaused) {
                                        activeActivity = act;
                                        break;
                                    }
                                    if (!fallbackActivity) {
                                        fallbackActivity = act;
                                    } else {
                                        env->DeleteLocalRef(act);
                                    }
                                }
                            }
                        }

                        if (activeActivity && fallbackActivity) {
                            env->DeleteLocalRef(fallbackActivity);
                            fallbackActivity = nullptr;
                        }
                        jobject     targetActivity = activeActivity ? activeActivity : fallbackActivity;
                        JniLocalRef targetActivityRef{env, targetActivity};

                        if (targetActivity) {
                            jclass          activityCls = env->FindClass("android/app/Activity");
                            JniLocalRef     activityClsRef{env, activityCls};
                            jmethodID const getWindowMid =
                                (!clearException() && activityCls)
                                    ? env->GetMethodID(activityCls, "getWindow", "()Landroid/view/Window;")
                                    : nullptr;
                            jobject     windowObj = (!clearException() && getWindowMid)
                                                      ? env->CallObjectMethod(targetActivity, getWindowMid)
                                                      : nullptr;
                            JniLocalRef windowObjRef{env, windowObj};

                            if (!clearException() && windowObj) {
                                jclass          windowCls = env->FindClass("android/view/Window");
                                JniLocalRef     windowClsRef{env, windowCls};
                                jmethodID const getDecorViewMid =
                                    (!clearException() && windowCls)
                                        ? env->GetMethodID(windowCls, "getDecorView", "()Landroid/view/View;")
                                        : nullptr;
                                jobject     decorViewObj = (!clearException() && getDecorViewMid)
                                                             ? env->CallObjectMethod(windowObj, getDecorViewMid)
                                                             : nullptr;
                                JniLocalRef decorViewRef{env, decorViewObj};

                                if (!clearException() && decorViewObj) {
                                    jclass          viewCls = env->FindClass("android/view/View");
                                    JniLocalRef     viewClsRef{env, viewCls};
                                    jmethodID const getRootInsetsMid = (!clearException() && viewCls)
                                                                         ? env->GetMethodID(
                                                                               viewCls,
                                                                               "getRootWindowInsets",
                                                                               "()Landroid/view/WindowInsets;"
                                                                           )
                                                                         : nullptr;
                                    jobject         rootInsetsObj    = (!clearException() && getRootInsetsMid)
                                                                         ? env->CallObjectMethod(decorViewObj, getRootInsetsMid)
                                                                         : nullptr;
                                    JniLocalRef     rootInsetsRef{env, rootInsetsObj};

                                    if (!clearException() && rootInsetsObj) {
                                        jclass      windowInsetsCls = env->FindClass("android/view/WindowInsets");
                                        JniLocalRef windowInsetsClsRef{env, windowInsetsCls};
                                        if (!clearException() && windowInsetsCls) {
                                            // Path A (API 30+): WindowInsets.Type.displayCutout() + systemBars().
                                            jclass      typeCls = env->FindClass("android/view/WindowInsets$Type");
                                            JniLocalRef typeClsRef{env, typeCls};
                                            if (!clearException() && typeCls) {
                                                jmethodID const displayCutoutTypeMid =
                                                    env->GetStaticMethodID(typeCls, "displayCutout", "()I");
                                                bool const hasCutoutTypeMid =
                                                    !clearException() && displayCutoutTypeMid != nullptr;
                                                jmethodID const systemBarsTypeMid =
                                                    env->GetStaticMethodID(typeCls, "systemBars", "()I");
                                                bool const hasSysBarsTypeMid =
                                                    !clearException() && systemBarsTypeMid != nullptr;
                                                jmethodID const getInsetsIgnoringVisMid = env->GetMethodID(
                                                    windowInsetsCls,
                                                    "getInsetsIgnoringVisibility",
                                                    "(I)Landroid/graphics/Insets;"
                                                );
                                                bool const hasGetInsetsIgnoringVisMid =
                                                    !clearException() && getInsetsIgnoringVisMid != nullptr;
                                                jmethodID const getInsetsMid = env->GetMethodID(
                                                    windowInsetsCls,
                                                    "getInsets",
                                                    "(I)Landroid/graphics/Insets;"
                                                );
                                                bool const hasGetInsetsMid =
                                                    !clearException() && getInsetsMid != nullptr;

                                                jclass      insetsCls = env->FindClass("android/graphics/Insets");
                                                JniLocalRef insetsClsRef{env, insetsCls};
                                                if (!clearException() && insetsCls) {
                                                    jfieldID const leftFid  = env->GetFieldID(insetsCls, "left", "I");
                                                    bool const     hasLeft  = !clearException() && leftFid != nullptr;
                                                    jfieldID const topFid   = env->GetFieldID(insetsCls, "top", "I");
                                                    bool const     hasTop   = !clearException() && topFid != nullptr;
                                                    jfieldID const rightFid = env->GetFieldID(insetsCls, "right", "I");
                                                    bool const     hasRight = !clearException() && rightFid != nullptr;
                                                    jfieldID const bottomFid =
                                                        env->GetFieldID(insetsCls, "bottom", "I");
                                                    bool const hasBottom = !clearException() && bottomFid != nullptr;

                                                    if (hasLeft && hasTop && hasRight && hasBottom) {
                                                        auto readInsetsObj =
                                                            [&](jobject                   insetsObj,
                                                                core::ui::SafeAreaInsets& out) noexcept {
                                                                if (!insetsObj) return false;
                                                                jint const l = env->GetIntField(insetsObj, leftFid);
                                                                if (clearException()) return false;
                                                                jint const t = env->GetIntField(insetsObj, topFid);
                                                                if (clearException()) return false;
                                                                jint const r = env->GetIntField(insetsObj, rightFid);
                                                                if (clearException()) return false;
                                                                jint const b = env->GetIntField(insetsObj, bottomFid);
                                                                if (clearException()) return false;
                                                                out.left   = std::max(0.0f, static_cast<float>(l));
                                                                out.top    = std::max(0.0f, static_cast<float>(t));
                                                                out.right  = std::max(0.0f, static_cast<float>(r));
                                                                out.bottom = std::max(0.0f, static_cast<float>(b));
                                                                return true;
                                                            };

                                                        core::ui::SafeAreaInsets cutoutInsets{};
                                                        core::ui::SafeAreaInsets sysBarsInsets{};
                                                        bool                     gotCutout  = false;
                                                        bool                     gotSysBars = false;

                                                        if (hasCutoutTypeMid && hasGetInsetsIgnoringVisMid) {
                                                            jint const cutoutMask =
                                                                env->CallStaticIntMethod(typeCls, displayCutoutTypeMid);
                                                            if (!clearException()) {
                                                                jobject obj = env->CallObjectMethod(
                                                                    rootInsetsObj,
                                                                    getInsetsIgnoringVisMid,
                                                                    cutoutMask
                                                                );
                                                                JniLocalRef objRef{env, obj};
                                                                if (!clearException() && obj) {
                                                                    gotCutout = readInsetsObj(obj, cutoutInsets);
                                                                }
                                                            }
                                                        }

                                                        if (hasSysBarsTypeMid && hasGetInsetsMid) {
                                                            jint const sysBarsMask =
                                                                env->CallStaticIntMethod(typeCls, systemBarsTypeMid);
                                                            if (!clearException()) {
                                                                jobject obj = env->CallObjectMethod(
                                                                    rootInsetsObj,
                                                                    getInsetsMid,
                                                                    sysBarsMask
                                                                );
                                                                JniLocalRef objRef{env, obj};
                                                                if (!clearException() && obj) {
                                                                    gotSysBars = readInsetsObj(obj, sysBarsInsets);
                                                                }
                                                            }
                                                        }

                                                        if (gotCutout || gotSysBars) {
                                                            snapshot.safeArea.left =
                                                                std::max(cutoutInsets.left, sysBarsInsets.left);
                                                            snapshot.safeArea.top =
                                                                std::max(cutoutInsets.top, sysBarsInsets.top);
                                                            snapshot.safeArea.right =
                                                                std::max(cutoutInsets.right, sysBarsInsets.right);
                                                            snapshot.safeArea.bottom =
                                                                std::max(cutoutInsets.bottom, sysBarsInsets.bottom);
                                                            snapshot.hasSafeArea = true;
                                                        }
                                                    }
                                                }
                                            }

                                            // Path B (API 28-29 fallback): WindowInsets.getDisplayCutout().
                                            if (!snapshot.hasSafeArea) {
                                                jmethodID const getDisplayCutoutMid = env->GetMethodID(
                                                    windowInsetsCls,
                                                    "getDisplayCutout",
                                                    "()Landroid/view/DisplayCutout;"
                                                );
                                                if (!clearException() && getDisplayCutoutMid) {
                                                    jobject cutoutObj =
                                                        env->CallObjectMethod(rootInsetsObj, getDisplayCutoutMid);
                                                    JniLocalRef cutoutRef{env, cutoutObj};
                                                    if (!clearException()) {
                                                        if (!cutoutObj) {
                                                            snapshot.safeArea    = {};
                                                            snapshot.hasSafeArea = true;
                                                        } else {
                                                            jclass cutoutCls =
                                                                env->FindClass("android/view/DisplayCutout");
                                                            JniLocalRef cutoutClsRef{env, cutoutCls};
                                                            if (!clearException() && cutoutCls) {
                                                                auto readCutoutInset = [&](char const* name,
                                                                                           float&      out) noexcept {
                                                                    jmethodID const mid =
                                                                        env->GetMethodID(cutoutCls, name, "()I");
                                                                    if (clearException() || !mid) return false;
                                                                    jint const val = env->CallIntMethod(cutoutObj, mid);
                                                                    if (clearException()) return false;
                                                                    out = std::max(0.0f, static_cast<float>(val));
                                                                    return true;
                                                                };
                                                                core::ui::SafeAreaInsets cutout{};
                                                                if (readCutoutInset("getSafeInsetLeft", cutout.left)
                                                                    && readCutoutInset("getSafeInsetTop", cutout.top)
                                                                    && readCutoutInset(
                                                                        "getSafeInsetRight",
                                                                        cutout.right
                                                                    )
                                                                    && readCutoutInset(
                                                                        "getSafeInsetBottom",
                                                                        cutout.bottom
                                                                    )) {
                                                                    snapshot.safeArea    = cutout;
                                                                    snapshot.hasSafeArea = true;
                                                                }
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    return snapshot;
}
#endif

void flipRowsVerticalInPlace(uint8_t* rgba, int width, int height) {
    if (!rgba || width <= 0 || height <= 1) return;
    size_t const         stride = static_cast<size_t>(width) * 4u;
    std::vector<uint8_t> tmp(stride);
    for (int y = 0; y < height / 2; ++y) {
        uint8_t* top = rgba + static_cast<size_t>(y) * stride;
        uint8_t* bot = rgba + static_cast<size_t>(height - 1 - y) * stride;
        std::memcpy(tmp.data(), top, stride);
        std::memcpy(top, bot, stride);
        std::memcpy(bot, tmp.data(), stride);
    }
}

#if defined(__ANDROID__)
[[nodiscard]] int currentGlesMajorVersion() {
    auto const* version = reinterpret_cast<char const*>(glGetString(GL_VERSION));
    int         major   = 0;
    return version && std::sscanf(version, "OpenGL ES %d", &major) == 1 ? major : 0;
}

struct ReadbackStateGuard {
    GLenum const target;
    GLint        prevReadFbo    = 0;
    GLint        prevAlign      = 4;
    GLint        prevRowLength  = 0;
    GLint        prevSkipRows   = 0;
    GLint        prevSkipPixels = 0;
    GLint        prevPackBuffer = 0;
    bool         changedFbo     = false;

    ReadbackStateGuard(GLuint fbo, bool es3) : target(es3 ? GL_READ_FRAMEBUFFER : GL_FRAMEBUFFER) {
        glGetIntegerv(es3 ? GL_READ_FRAMEBUFFER_BINDING : GL_FRAMEBUFFER_BINDING, &prevReadFbo);
        changedFbo = static_cast<GLint>(fbo) != prevReadFbo;
        if (changedFbo) glBindFramebuffer(target, fbo);

        glGetIntegerv(GL_PACK_ALIGNMENT, &prevAlign);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        if (es3) {
            glGetIntegerv(GL_PACK_ROW_LENGTH, &prevRowLength);
            glGetIntegerv(GL_PACK_SKIP_ROWS, &prevSkipRows);
            glGetIntegerv(GL_PACK_SKIP_PIXELS, &prevSkipPixels);
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prevPackBuffer);
            glPixelStorei(GL_PACK_ROW_LENGTH, 0);
            glPixelStorei(GL_PACK_SKIP_ROWS, 0);
            glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        }
    }

    ~ReadbackStateGuard() {
        if (target == GL_READ_FRAMEBUFFER) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(prevPackBuffer));
            glPixelStorei(GL_PACK_SKIP_PIXELS, prevSkipPixels);
            glPixelStorei(GL_PACK_SKIP_ROWS, prevSkipRows);
            glPixelStorei(GL_PACK_ROW_LENGTH, prevRowLength);
        }
        glPixelStorei(GL_PACK_ALIGNMENT, prevAlign);
        if (changedFbo) glBindFramebuffer(target, static_cast<GLuint>(prevReadFbo));
    }
};

void drainReadbackErrors() {
    for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; ++i) {}
}

template <typename Byte>
[[nodiscard]] bool readBoundRgba(int width, int height, std::vector<Byte>& outRgba) {
    static_assert(sizeof(Byte) == 1);
    outRgba.resize(static_cast<size_t>(width) * height * 4u);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, outRgba.data());
    if (glGetError() == GL_NO_ERROR) return true;
    outRgba.clear();
    return false;
}

// Only swap is hooked. Keep names within one capture so even an unobserved
// context destruction and address reuse between swaps cannot alias them.
struct ThumbnailScratch {
    std::atomic<uint64_t> const& liveGeneration;
    uint64_t const               generation;
    EGLContext const             owner;
    GLuint                       fbo{};
    GLuint                       color{};

    explicit ThumbnailScratch(std::atomic<uint64_t> const& current)
    : liveGeneration(current), generation(current.load(std::memory_order_acquire)), owner(::eglGetCurrentContext()) {}

    ThumbnailScratch(ThumbnailScratch const&) = delete;
    ThumbnailScratch& operator=(ThumbnailScratch const&) = delete;

    ~ThumbnailScratch() {
        if (owner == EGL_NO_CONTEXT || owner != ::eglGetCurrentContext()
            || generation != liveGeneration.load(std::memory_order_acquire)) return;
        if (fbo) glDeleteFramebuffers(1, &fbo);
        if (color) glDeleteRenderbuffers(1, &color);
    }
};

struct ThumbnailBlitGuard {
    ReadbackStateGuard readback;
    GLint              drawFbo{};
    GLint              renderbuffer{};
    GLboolean          scissor{};

    explicit ThumbnailBlitGuard(GLuint source) : readback(source, true) {
        // The scratch FBO also becomes the read target, even if source was already bound.
        readback.changedFbo = true;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
        scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
    }

    ~ThumbnailBlitGuard() {
        if (scissor) glEnable(GL_SCISSOR_TEST);
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(renderbuffer));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(drawFbo));
    }
};
#endif

template <typename Byte>
[[nodiscard]] bool readFramebufferRgba(GLuint fbo, int width, int height, std::vector<Byte>& outRgba) {
    static_assert(sizeof(Byte) == 1);
#if defined(__ANDROID__)
    if (width <= 0 || height <= 0) return false;
    int const major = currentGlesMajorVersion();
    if (!major) return false;

    {
        drainReadbackErrors();
        ReadbackStateGuard guard(fbo, major >= 3);
        if (glGetError() != GL_NO_ERROR) {
            outRgba.clear();
            return false;
        }
        if (!readBoundRgba(width, height, outRgba)) return false;
    }

    flipRowsVerticalInPlace(reinterpret_cast<uint8_t*>(outRgba.data()), width, height);
    return true;
#else
    (void)fbo;
    (void)width;
    (void)height;
    (void)outRgba;
    return false;
#endif
}

[[nodiscard]] bool readDefaultFramebufferRgba(int width, int height, std::vector<uint8_t>& outRgba) {
    return readFramebufferRgba(0, width, height, outRgba);
}

[[nodiscard]] uint64_t monotonicNowMs() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count()
    );
}

void loadReplayUIFonts() { playback::ui::loadReplayUiFonts(ImGui::GetIO(), editor::ui::kBaseFontSize); }

unsigned int eglSwapBuffersDetour(void* dpy, void* surface) {
    return AndroidEglOverlay::instance().onEglSwapBuffers(dpy, surface);
}

struct DetourDepthGuard {
    std::unique_lock<std::mutex>& lock;
    std::condition_variable&      cv;
    std::atomic<int>&             depth;
    int*                          leases;
    ~DetourDepthGuard() {
        if (!lock.owns_lock()) lock.lock();
        bool const lastLease = leases && --*leases == 0;
        if (--depth == 0 || lastLease) cv.notify_all();
    }
};

} // namespace

AndroidEglOverlay::AndroidEglOverlay() = default;

AndroidEglOverlay::~AndroidEglOverlay() = default;

AndroidEglOverlay& AndroidEglOverlay::instance() {
    // A failed disable must keep the detour and its state alive, even during static destruction.
    static auto* const instance = new AndroidEglOverlay;
    return *instance;
}

void AndroidEglOverlay::setContext(state::EditorContext* context) {
    std::lock_guard lock(mCallbackMutex);
    mEditorContext = context;
}

void AndroidEglOverlay::setFrameRenderCallback(FrameRenderCallback cb) {
    std::lock_guard lock(mCallbackMutex);
    mFrameRenderCallback = std::move(cb);
}

void AndroidEglOverlay::setSafeAreaInsets(float left, float top, float right, float bottom) noexcept {
    auto const      sanitize = [](float v) noexcept { return (std::isfinite(v) && v > 0.0f) ? v : 0.0f; };
    std::lock_guard lock(mSafeAreaMutex);
    mSafeAreaInsets = core::ui::SafeAreaInsets{
        sanitize(left),
        sanitize(top),
        sanitize(right),
        sanitize(bottom),
    };
}

core::ui::SafeAreaInsets AndroidEglOverlay::safeAreaInsets() const noexcept {
    std::lock_guard lock(mSafeAreaMutex);
    return mSafeAreaInsets;
}

void AndroidEglOverlay::setFontScale(float scale) noexcept {
    float const sanitized = (std::isfinite(scale) && scale > 0.0f) ? std::clamp(scale, 0.85f, 1.5f) : 1.0f;
    mFontScale.store(sanitized, std::memory_order_release);
}

float AndroidEglOverlay::fontScale() const noexcept { return mFontScale.load(std::memory_order_acquire); }

bool AndroidEglOverlay::installHook() {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    std::unique_lock lifecycle(mLifecycleMutex, std::try_to_lock);
    if (!lifecycle) return false;
    std::unique_lock lock(mSwapMutex);
    if (mSwapAttached || mDrainPending) {
        // An unsuccessful uninstall still owns this hook and must be retried first.
        return mHooked.load(std::memory_order_acquire);
    }
    mHooked.store(false, std::memory_order_release);
    invalidateEglReadiness();

    void* sym = resolveSymbol("eglSwapBuffers", {"libEGL.so"});
    if (!sym) {
        lock.unlock();
        log::error(game::activeContext(), "AndroidEglOverlay: eglSwapBuffers symbol not found");
        return false;
    }

    clearOrigPtr(mOrigEglSwapBuffers);
    auto* detour  = reinterpret_cast<pl::memory::FuncPtr>(&eglSwapBuffersDetour);
    mSwapTarget   = sym;
    mSwapAttached = pl::memory::hook(sym, detour, &mOrigEglSwapBuffers, pl::memory::HookPriority::Highest) == 0;
    if (!mSwapAttached || loadOrigPtr(mOrigEglSwapBuffers) == nullptr) {
        // Admission is still locked: no caller can have borrowed this trampoline.
        if (mSwapAttached && pl::memory::unhook(sym, detour)) mSwapAttached = false;
        if (!mSwapAttached) clearOrigPtr(mOrigEglSwapBuffers);
        mDrainPending = mSwapAttached || mActiveDetourDepth != 0;
        lock.unlock();
        log::error(game::activeContext(), "AndroidEglOverlay: failed to hook eglSwapBuffers");
        return false;
    }

    core::ui::globalInputModeTracker().reset(core::ui::InputMode::Touch);
    mPaused.store(false, std::memory_order_release);
    mHooked.store(true, std::memory_order_release);
    lock.unlock();
    log::info(game::activeContext(), "AndroidEglOverlay: hooked eglSwapBuffers at {}", sym);
    return true;
#else
    return false;
#endif
}

bool AndroidEglOverlay::uninstallHook() {
    std::unique_lock lifecycle(mLifecycleMutex, std::try_to_lock);
    if (!lifecycle) return false;
    {
        std::lock_guard lock(mSwapMutex);
        mHooked.store(false, std::memory_order_release);
        invalidateEglReadiness();
        mDrainPending    = true;
        mTeardownPending = true;
        mSwapCv.notify_all();
    }
    {
        std::lock_guard lock(mCaptureMutex);
        mCapture.pending = false;
        mCapture.done    = true;
        mCapture.ok      = false;
    }
    mCaptureCv.notify_all();
    cancelReplayThumbnailCapture(0);
    serviceThumbnailRgba(0, 0);

    std::unique_lock lock(mSwapMutex);
    serviceBackendTeardown(lock);
    // Give a live renderer a chance to delete its GL objects. Paused/destroyed
    // surfaces may never swap again, but export passes must also finish before teardown.
    if (mTeardownPending && !mPaused.load(std::memory_order_acquire)) {
        mSwapCv.wait_for(lock, std::chrono::milliseconds(100), [this] { return !mTeardownPending; });
    }
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    if (!mSwapCv.wait_until(lock, deadline, [this] { return !mBackendBusy && mTrampolineLeases == 0; })) {
        lock.unlock();
        log::error(
            game::activeContext(),
            "AndroidEglOverlay: backend or swap trampoline still active; retaining swap hook for retry"
        );
        return false;
    }
    // In-flight scratch objects need their original generation until rendering drains.
    mThumbnailContextGeneration.fetch_add(1, std::memory_order_acq_rel);
    // Admission remains locked from the last lease check through trampoline retirement.
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (mSwapAttached
        && !pl::memory::unhook(mSwapTarget, reinterpret_cast<pl::memory::FuncPtr>(&eglSwapBuffersDetour))) {
        lock.unlock();
        log::error(
            game::activeContext(),
            "AndroidEglOverlay: failed to unhook eglSwapBuffers; retaining state for retry"
        );
        return false;
    }
#endif
    mSwapAttached = false;
    clearOrigPtr(mOrigEglSwapBuffers);
    if (!mSwapCv.wait_until(lock, deadline, [this] { return mActiveDetourDepth == 0; })) {
        lock.unlock();
        log::error(
            game::activeContext(),
            "AndroidEglOverlay: restored swap calls still active; retaining state for retry"
        );
        return false;
    }
    bool const abandonBackend = std::exchange(mTeardownPending, false);
    lock.unlock();
    if (abandonBackend) shutdownImGui();
#if defined(__ANDROID__)
    retiredFbos().clear();
#endif
    gExportFboReleasePending.store(false, std::memory_order_release);
    setSeekFreezeCaptureArmed(false);
    mThumbnailLoader.stop();
    lock.lock();
    mDrainPending = false;
    return true;
}

bool AndroidEglOverlay::onOwningContext() const noexcept {
#if defined(__ANDROID__)
    return mBackendThread == std::this_thread::get_id() && mBoundEglContext != EGL_NO_CONTEXT
        && ::eglGetCurrentContext() == mBoundEglContext;
#else
    return false;
#endif
}

void AndroidEglOverlay::serviceBackendTeardown(std::unique_lock<std::mutex>& lock) {
    // A busy frame owns the non-atomic backend fields and will service the request on its way out.
    if (!mTeardownPending || mBackendBusy) return;
    if ((mImguiInitialized || mBoundEglContext) && !onOwningContext()) return;

    mBackendBusy = true;
    lock.unlock();
    shutdownImGui();
    lock.lock();
    mBackendBusy     = false;
    mTeardownPending = false;
    mSwapCv.notify_all();
}

void AndroidEglOverlay::shutdownImGui() {
    mThumbnailContextGeneration.fetch_add(1, std::memory_order_acq_rel);
    invalidateEglReadiness();
    serviceThumbnailRgba(0, 0);
    bool const onBoundGlCtx = onOwningContext();
    clearFrozenGameFrame(onBoundGlCtx);
    clearExportOffscreenFbo(onBoundGlCtx);
    clearThumbnailTextures(onBoundGlCtx);
    mThumbnailBudget = {};
    mThumbnailLoader.reset();

    if (mImguiContext) {
        ImGui::SetCurrentContext(mImguiContext);
        if (mImguiInitialized) {
#if defined(__ANDROID__)
            if (!onBoundGlCtx) abandonImGuiGlObjects();
#endif
            ImGui_ImplOpenGL3_Shutdown();
        }
        ImGui::DestroyContext(mImguiContext);
        mImguiContext = nullptr;
    }

    mImguiInitialized = false;
    {
        std::lock_guard lock(mSwapMutex);
        mBackendThread = {};
    }
#if defined(__ANDROID__)
    mBoundEglContext = EGL_NO_CONTEXT;
#else
    mBoundEglContext = nullptr;
#endif
    resetSoftKeyboard();
    mHasBaseStyle          = false;
    mHasAppliedStyleScale  = false;
    mLastStyledDpiScale    = 0.0f;
    mLastStyledUiScale     = 0.0f;
    mLastStyledIsTouch     = true;
    mCachedNativeDensity   = 0.0f;
    mCachedDensityWidth    = 0;
    mCachedDensityHeight   = 0;
    mDensityRetryCountdown = 0;
    mMaxRenderTargetSize.store(0, std::memory_order_relaxed);
}

bool AndroidEglOverlay::isHooked() const noexcept { return mHooked.load(std::memory_order_acquire); }

bool AndroidEglOverlay::hasRetainedState() const noexcept {
    std::lock_guard lock(mSwapMutex);
    return mSwapAttached || mDrainPending || mActiveDetourDepth != 0 || mBackendBusy;
}

void AndroidEglOverlay::invalidateEglReadiness() noexcept { mEglGeneration.fetch_add(1, std::memory_order_acq_rel); }

bool AndroidEglOverlay::isEglReady() const noexcept {
    return isHooked() && !mPaused.load(std::memory_order_acquire)
        && mReadyEglGeneration.load(std::memory_order_acquire) == mEglGeneration.load(std::memory_order_acquire);
}

uint64_t AndroidEglOverlay::frameCount() const noexcept { return mFrameCount.load(std::memory_order_relaxed); }

void AndroidEglOverlay::setExportRenderSizeActive(bool active) noexcept {
    mExportRenderSizeActive.store(active, std::memory_order_release);
    if (!active) {
        AndroidInputBridge::instance().setCoordinateScale(1.0f, 1.0f);
    }
}

void AndroidEglOverlay::setSeekFreezeCaptureArmed(bool armed) noexcept {
    mSeekFreezeCaptureArmed.store(armed, std::memory_order_release);
}

void AndroidEglOverlay::setNumericSoftKeyboardRequested(bool numeric) noexcept {
    std::lock_guard lock(mKeyboardMutex);
    mNumericSoftKeyboardRequested = numeric && !mPaused.load(std::memory_order_acquire);
}

void AndroidEglOverlay::setJavaVm(void* javaVm) noexcept { mJavaVm.store(javaVm, std::memory_order_release); }

int AndroidEglOverlay::softKeyboardHeightPx() const noexcept {
    std::lock_guard lock(mKeyboardMutex);
    return mSoftKeyboardHeightPx;
}

bool AndroidEglOverlay::readFramebufferForExport(uint32_t& w, uint32_t& h, std::vector<uint8_t>& rgba) {
    if (mBoundEglContext && !onOwningContext()) return false;
    unsigned int fbo    = 0;
    int          width  = mSurfaceWidth.load(std::memory_order_relaxed);
    int          height = mSurfaceHeight.load(std::memory_order_relaxed);
    if (mExportOffscreenFbo != 0 && mExportOffscreenW > 0 && mExportOffscreenH > 0) {
        fbo    = mExportOffscreenFbo;
        width  = mExportOffscreenW;
        height = mExportOffscreenH;
    }
    if (!readFramebufferRgba(fbo, width, height, rgba)) return false;
    w = static_cast<uint32_t>(width);
    h = static_cast<uint32_t>(height);
    return true;
}

int AndroidEglOverlay::maxRenderTargetSize() const noexcept {
    return mMaxRenderTargetSize.load(std::memory_order_relaxed);
}

int AndroidEglOverlay::surfaceWidth() const noexcept { return mSurfaceWidth.load(std::memory_order_relaxed); }

int AndroidEglOverlay::surfaceHeight() const noexcept { return mSurfaceHeight.load(std::memory_order_relaxed); }

bool AndroidEglOverlay::waitForActiveDetours(int timeoutMs) const noexcept {
    std::unique_lock lock(mSwapMutex);
    return mSwapCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] {
        return mActiveDetourDepth == 0 && !mBackendBusy;
    });
}

void AndroidEglOverlay::onActivityPause() {
    mPaused.store(true, std::memory_order_release);
    mSwapCv.notify_all();
    invalidateEglReadiness();
    cancelReplayThumbnailCapture(0);
    serviceThumbnailRgba(0, 0);
    AndroidInputBridge::instance().releaseAllForPause();
    resetSoftKeyboard();

    {
        std::lock_guard lock(mCaptureMutex);
        if (mCapture.pending) {
            mCapture.pending = false;
            mCapture.done    = true;
            mCapture.ok      = false;
        }
    }
    mCaptureCv.notify_all();
}

void AndroidEglOverlay::onActivityResume() {
    mMetricsDirty.store(true, std::memory_order_release);
    mPaused.store(false, std::memory_order_release);
}

bool AndroidEglOverlay::captureNextFrameRgba(
    std::vector<uint8_t>& outRgba,
    int&                  outW,
    int&                  outH,
    int                   timeoutMs,
    bool                  captureBeforeUi
) {
    if (!mHooked.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard  reqLock(mCaptureRequestMutex);
    std::unique_lock lock(mCaptureMutex);
    mCapture.rgba.clear();
    mCapture.width    = 0;
    mCapture.height   = 0;
    mCapture.ok       = false;
    mCapture.done     = false;
    mCapture.beforeUi = captureBeforeUi;
    mCapture.pending  = true;

    bool const completed = mCaptureCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() {
        return mCapture.done || !mHooked.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire);
    });
    if (!completed || !mCapture.done || !mCapture.ok) {
        mCapture.pending = false;
        return false;
    }

    outRgba = std::move(mCapture.rgba);
    outW    = mCapture.width;
    outH    = mCapture.height;
    return true;
}

template <typename Byte>
bool AndroidEglOverlay::readThumbnailRgba(
    unsigned int fbo, int& width, int& height, uint32_t targetWidth, uint32_t targetHeight, std::vector<Byte>& rgba
) {
#if defined(__ANDROID__)
    rgba.clear();
    if (!fbo) {
        EGLSurface const readSurface = ::eglGetCurrentSurface(EGL_READ);
        EGLSurface const drawSurface = ::eglGetCurrentSurface(EGL_DRAW);
        if (readSurface == EGL_NO_SURFACE) return false;
        if (readSurface != drawSurface) {
            EGLDisplay const display = ::eglGetCurrentDisplay();
            EGLint           readW{}, readH{};
            if (display == EGL_NO_DISPLAY || !::eglQuerySurface(display, readSurface, EGL_WIDTH, &readW)
                || !::eglQuerySurface(display, readSurface, EGL_HEIGHT, &readH) || readW != width || readH != height) {
                return false;
            }
        }
    }
    if (width > 0 && height > 0 && targetWidth && targetHeight
        && (targetWidth < uint32_t(width) || targetHeight < uint32_t(height)) && onOwningContext()
        && currentGlesMajorVersion() >= 3) {
        int const dstW = static_cast<int>(std::min(targetWidth, uint32_t(width)));
        int const dstH = static_cast<int>(std::min(targetHeight, uint32_t(height)));
        auto const tryBlit = [&] {
            ThumbnailScratch scratch(mThumbnailContextGeneration);
            drainReadbackErrors();
            ThumbnailBlitGuard guard(fbo);
            if (glGetError() != GL_NO_ERROR) return false;
            glGenFramebuffers(1, &scratch.fbo);
            glGenRenderbuffers(1, &scratch.color);
            if (glGetError() != GL_NO_ERROR || !scratch.fbo || !scratch.color) return false;
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, scratch.fbo);
            glBindRenderbuffer(GL_RENDERBUFFER, scratch.color);
            if (glGetError() != GL_NO_ERROR) return false;
            glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, dstW, dstH);
            glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, scratch.color);
            if (glGetError() != GL_NO_ERROR
                || glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                return false;
            }
            glBlitFramebuffer(0, 0, width, height, 0, 0, dstW, dstH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            if (glGetError() != GL_NO_ERROR) return false;

            glBindFramebuffer(GL_READ_FRAMEBUFFER, scratch.fbo);
            if (glGetError() != GL_NO_ERROR) return false;
            return readBoundRgba(dstW, dstH, rgba);
        };
        if (tryBlit()) {
            flipRowsVerticalInPlace(reinterpret_cast<uint8_t*>(rgba.data()), dstW, dstH);
            width  = dstW;
            height = dstH;
            return true;
        }
    }
#else
    (void)targetWidth;
    (void)targetHeight;
#endif
    // Keep the original dimensions for the caller's CPU conversion on any GPU failure.
    return readFramebufferRgba(fbo, width, height, rgba);
}

bool AndroidEglOverlay::requestThumbnailRgba(
    uint64_t                                       frameIndex,
    std::function<void(game::FrameCaptureReceipt)> done,
    uint32_t                                       targetWidth,
    uint32_t                                       targetHeight
) {
    std::lock_guard lock(mThumbnailCaptureMutex);
    if (!done || mThumbnailCompletion || !isEglReady()) return false;
    mThumbnailGeneration   = mEglGeneration.load(std::memory_order_acquire);
    mThumbnailFrameIndex   = frameIndex;
    mThumbnailTargetWidth  = targetWidth;
    mThumbnailTargetHeight = targetHeight;
    mThumbnailCompletion   = std::move(done);
    return true;
}

// A zero extent cancels pending work without touching GL. The completion can re-enter the provider.
void AndroidEglOverlay::serviceThumbnailRgba(int width, int height) {
    std::function<void(game::FrameCaptureReceipt)> done;
    game::FrameCaptureReceipt                      receipt{};
    uint64_t                                       generation;
    uint32_t                                       targetWidth, targetHeight;
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        if (!mThumbnailCompletion) return;
        done.swap(mThumbnailCompletion);
        receipt.frameIndex = mThumbnailFrameIndex;
        generation         = mThumbnailGeneration;
        targetWidth        = mThumbnailTargetWidth;
        targetHeight       = mThumbnailTargetHeight;
    }
    if (width <= 0 || height <= 0 || (mBoundEglContext && !onOwningContext())
        || generation != mEglGeneration.load(std::memory_order_acquire)) {
        receipt.error.code = game::ErrorCode::Cancelled;
    } else {
        try {
            // The scene hook schedules both thumbnails and export frames before ImGui.
            bool const resized = AndroidGameRuntime::instance().isExportRenderSizeActive();
            if (resized) {
                width  = mExportOffscreenW;
                height = mExportOffscreenH;
            }
            auto const fbo = resized ? mExportOffscreenFbo : 0;
            if ((resized && !fbo)
                || !readThumbnailRgba(fbo, width, height, targetWidth, targetHeight, receipt.rgbaBytes)) {
                receipt.error.code = game::ErrorCode::Failed;
            } else if (generation != mEglGeneration.load(std::memory_order_acquire)) {
                receipt.error.code = game::ErrorCode::Cancelled;
            } else {
                receipt.width  = static_cast<uint32_t>(width);
                receipt.height = static_cast<uint32_t>(height);
            }
        } catch (...) {
            receipt.error.code = game::ErrorCode::Failed;
        }
    }
    if (receipt.error.code != game::ErrorCode::None) receipt.rgbaBytes.clear();
    done(std::move(receipt));
}

void AndroidEglOverlay::requestReplayThumbnailCapture() { requestReplayThumbnailCapture(0); }

void AndroidEglOverlay::requestReplayThumbnailCapture(uint64_t sessionId) {
    if (sessionId == 0) {
        return;
    }
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        mThumbnailCaptureReady = false;
        mThumbnailCaptureRgba.clear();
        mThumbnailCaptureW           = 0;
        mThumbnailCaptureH           = 0;
        mThumbnailRequestedSessionId = sessionId;
        mThumbnailCapturedSessionId  = 0;
        mThumbnailCapturePending     = true;
    }
    mThumbnailCaptureCv.notify_all();
}

void AndroidEglOverlay::cancelReplayThumbnailCapture(uint64_t sessionId) {
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        if (sessionId != 0 && sessionId != mThumbnailRequestedSessionId && sessionId != mThumbnailCapturedSessionId) {
            return;
        }
        mThumbnailCapturePending = false;
        mThumbnailCaptureReady   = false;
        mThumbnailCaptureRgba.clear();
        mThumbnailCaptureW           = 0;
        mThumbnailCaptureH           = 0;
        mThumbnailRequestedSessionId = 0;
        mThumbnailCapturedSessionId  = 0;
    }
    mThumbnailCaptureCv.notify_all();
}

bool AndroidEglOverlay::saveReplayThumbnail(std::filesystem::path const& output) {
    return saveReplayThumbnail(0, output);
}

bool AndroidEglOverlay::saveReplayThumbnail(uint64_t sessionId, std::filesystem::path const& output) {
    if (sessionId == 0) {
        return false;
    }

    std::vector<uint8_t> rgba;
    int                  w = 0;
    int                  h = 0;

    {
        std::unique_lock lock(mThumbnailCaptureMutex);
        if (mThumbnailCapturePending && mThumbnailRequestedSessionId == sessionId && !mThumbnailCaptureReady) {
            (void)mThumbnailCaptureCv.wait_for(lock, std::chrono::milliseconds(1000), [&]() {
                return !mThumbnailCapturePending || mThumbnailRequestedSessionId != sessionId || mThumbnailCaptureReady
                    || !mHooked.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire);
            });
        }
        if (mThumbnailRequestedSessionId == sessionId) {
            mThumbnailCapturePending     = false;
            mThumbnailRequestedSessionId = 0;
        }
        if (!mThumbnailCaptureReady || mThumbnailCapturedSessionId != sessionId) {
            return false;
        }
        rgba                        = std::move(mThumbnailCaptureRgba);
        w                           = mThumbnailCaptureW;
        h                           = mThumbnailCaptureH;
        mThumbnailCaptureW          = 0;
        mThumbnailCaptureH          = 0;
        mThumbnailCaptureReady      = false;
        mThumbnailCapturedSessionId = 0;
    }
    if (w <= 0 || h <= 0 || rgba.size() < static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
        return false;
    }

    visuals::CapturedFrame frame{};
    frame.width       = static_cast<uint32_t>(w);
    frame.height      = static_cast<uint32_t>(h);
    frame.rowPitch    = frame.width * 4u;
    frame.pixelFormat = visuals::FramePixelFormat::Rgba8;
    frame.pixels.resize(rgba.size());
    std::memcpy(frame.pixels.data(), rgba.data(), rgba.size());
    return visuals::writeReplayThumbnailPng(
        output,
        frame,
        visuals::kReplayThumbnailWidth,
        visuals::kReplayThumbnailHeight
    );
}

void* AndroidEglOverlay::acquireReplayThumbnailTexture(std::filesystem::path const& path) {
#if defined(__ANDROID__)
    if (!mImguiInitialized || mBoundEglContext == EGL_NO_CONTEXT || ::eglGetCurrentContext() != mBoundEglContext) {
        return nullptr;
    }

    std::string const keyStr = path.generic_string();
    auto const        found  = mThumbnailTextures.find(keyStr);
    if (found != mThumbnailTextures.end()) {
        found->second.lastUsedFrame = mThumbnailBudget.currentFrame;
        return reinterpret_cast<void*>(static_cast<uintptr_t>(found->second.texId));
    }

    if (!mThumbnailBudget.canUpload()) {
        return nullptr;
    }

    auto const decoded = mThumbnailLoader.request(path);
    if (!decoded || decoded->width == 0 || decoded->height == 0 || decoded->rgba.empty()) {
        return nullptr;
    }

    uint64_t const bytes = static_cast<uint64_t>(decoded->rgba.size());
    if (!makeThumbnailCacheRoom(bytes)) {
        return nullptr;
    }

    GLuint texId = 0;
    glGenTextures(1, &texId);
    if (texId == 0) {
        return nullptr;
    }

    bool const es3              = currentGlesMajorVersion() >= 3;
    GLint      prevTex          = 0;
    GLint      prevUnpack       = 4;
    GLint      prevRowLength    = 0;
    GLint      prevSkipRows     = 0;
    GLint      prevSkipPixels   = 0;
    GLint      prevUnpackBuffer = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevUnpack);
    if (es3) {
        glGetIntegerv(GL_UNPACK_ROW_LENGTH, &prevRowLength);
        glGetIntegerv(GL_UNPACK_SKIP_ROWS, &prevSkipRows);
        glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &prevSkipPixels);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prevUnpackBuffer);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }

    glBindTexture(GL_TEXTURE_2D, texId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (prevUnpack != 4) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }
    glTexImage2D(
        GL_TEXTURE_2D,
        0,
        GL_RGBA8,
        static_cast<GLsizei>(decoded->width),
        static_cast<GLsizei>(decoded->height),
        0,
        GL_RGBA,
        GL_UNSIGNED_BYTE,
        decoded->rgba.data()
    );

    if (prevUnpack != 4) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, prevUnpack);
    }
    if (es3) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(prevUnpackBuffer));
        glPixelStorei(GL_UNPACK_SKIP_PIXELS, prevSkipPixels);
        glPixelStorei(GL_UNPACK_SKIP_ROWS, prevSkipRows);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, prevRowLength);
    }
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));

    mThumbnailTextures.emplace(
        keyStr,
        GlThumbnailTexture{static_cast<unsigned int>(texId), mThumbnailBudget.currentFrame, bytes}
    );
    mThumbnailBudget.recordUpload();
    return reinterpret_cast<void*>(static_cast<uintptr_t>(texId));
#else
    (void)path;
    return nullptr;
#endif
}

bool AndroidEglOverlay::makeThumbnailCacheRoom(uint64_t bytesNeeded) {
    return visuals::makeThumbnailCacheRoom(
        mThumbnailTextures,
        bytesNeeded,
        mThumbnailBudget.currentFrame,
        visuals::ThumbnailCacheLimits{},
        [](GlThumbnailTexture const& entry) { return entry.bytes; },
        [](GlThumbnailTexture const& entry) { return entry.lastUsedFrame; },
        [](GlThumbnailTexture const&) { return true; },
        [this](auto it) {
#if defined(__ANDROID__)
            GLuint id = static_cast<GLuint>(it->second.texId);
            if (id != 0) {
                glDeleteTextures(1, &id);
            }
#endif
            mThumbnailTextures.erase(it);
        }
    );
}

void AndroidEglOverlay::clearThumbnailTextures(bool deleteGlObjects) {
#if defined(__ANDROID__)
    if (deleteGlObjects) {
        for (auto const& [key, entry] : mThumbnailTextures) {
            (void)key;
            GLuint id = static_cast<GLuint>(entry.texId);
            if (id != 0) {
                glDeleteTextures(1, &id);
            }
        }
    }
#else
    (void)deleteGlObjects;
#endif
    mThumbnailTextures.clear();
}

void AndroidEglOverlay::clearExportOffscreenFbo(bool deleteGlObjects) {
#if defined(__ANDROID__)
    RetiredFbo const
        target{mBoundEglContext, mExportOffscreenFbo, mExportOffscreenColorTex, mExportOffscreenDepthRbo};
    if (deleteGlObjects) {
        target.destroy();
        gExportFboReleasePending.store(false, std::memory_order_release);
    } else if (isHooked() && target.owner != EGL_NO_CONTEXT && target.fbo) {
        // Transfer the pending release to the old context before reusing the active slot.
        retiredFbos().push_back(target);
        gExportFboReleasePending.store(false, std::memory_order_release);
    }
#else
    (void)deleteGlObjects;
#endif
    mExportOffscreenFbo      = 0;
    mExportOffscreenColorTex = 0;
    mExportOffscreenDepthRbo = 0;
    mExportOffscreenW        = 0;
    mExportOffscreenH        = 0;
}

AndroidEglOverlay::ExportOffscreenPass::ExportOffscreenPass(ExportOffscreenPass&& other) noexcept
: mOverlay(std::exchange(other.mOverlay, nullptr)),
  mFbo(std::exchange(other.mFbo, 0)) {}

AndroidEglOverlay::ExportOffscreenPass&
AndroidEglOverlay::ExportOffscreenPass::operator=(ExportOffscreenPass&& other) noexcept {
    if (this != &other) {
        reset();
        mOverlay = std::exchange(other.mOverlay, nullptr);
        mFbo     = std::exchange(other.mFbo, 0);
    }
    return *this;
}

AndroidEglOverlay::ExportOffscreenPass::~ExportOffscreenPass() { reset(); }

void AndroidEglOverlay::ExportOffscreenPass::reset() noexcept {
    auto* overlay = std::exchange(mOverlay, nullptr);
    if (!overlay) return;
    mFbo = 0;
    std::unique_lock lock(overlay->mSwapMutex);
    overlay->mBackendBusy = false;
    overlay->serviceBackendTeardown(lock);
    overlay->mSwapCv.notify_all();
}

void AndroidEglOverlay::ExportOffscreenPass::presentToDefault() {
    if (*this) mOverlay->presentExportOffscreenFboToDefault();
}

AndroidEglOverlay::ExportOffscreenPass AndroidEglOverlay::beginExportOffscreenPass(int width, int height) {
#if defined(__ANDROID__)
    if (width <= 0 || height <= 0) return {};
    EGLContext const currentCtx = ::eglGetCurrentContext();
    if (currentCtx == EGL_NO_CONTEXT) return {};
    {
        std::unique_lock lock(mSwapMutex);
        if (mBackendBusy && mBackendThread != std::this_thread::get_id()) {
            mSwapCv.wait_for(lock, std::chrono::milliseconds(50), [this] {
                return !mBackendBusy || !isHooked() || mPaused.load(std::memory_order_acquire);
            });
        }
        if (!isHooked() || mBackendBusy || mPaused.load(std::memory_order_acquire)
            || (mBoundEglContext != EGL_NO_CONTEXT && !onOwningContext())) {
            return {};
        }
        int const maxSize = maxRenderTargetSize();
        if (maxSize > 0 && (width > maxSize || height > maxSize)) return {};
        mBoundEglContext = currentCtx;
        mBackendThread   = std::this_thread::get_id();
        mBackendBusy     = true;
    }
    // Even a failed allocation must release the claim and wake a pending uninstall.
    ExportOffscreenPass pass(this, 0);
    releaseRetiredFbos(currentCtx);
    if (gExportFboReleasePending.load(std::memory_order_acquire)) clearExportOffscreenFbo(true);
    pass.mFbo = acquireExportOffscreenFbo(width, height);
    if (!pass) return {};
    return pass;
#else
    (void)width;
    (void)height;
    return {};
#endif
}

uint32_t AndroidEglOverlay::acquireExportOffscreenFbo(int width, int height) {
#if defined(__ANDROID__)
    if (mExportOffscreenFbo != 0 && mExportOffscreenW == width && mExportOffscreenH == height) {
        return mExportOffscreenFbo;
    }

    GLint prevDrawFbo      = 0;
    GLint prevReadFbo      = 0;
    GLint prevTex          = 0;
    GLint prevRbo          = 0;
    GLint prevUnpackBuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &prevRbo);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prevUnpackBuffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

    clearExportOffscreenFbo(true);

    glGenFramebuffers(1, &mExportOffscreenFbo);
    glGenTextures(1, &mExportOffscreenColorTex);
    glGenRenderbuffers(1, &mExportOffscreenDepthRbo);
    if (mExportOffscreenFbo == 0 || mExportOffscreenColorTex == 0 || mExportOffscreenDepthRbo == 0) {
        clearExportOffscreenFbo(true);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
        glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prevRbo));
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(prevUnpackBuffer));
        return 0;
    }

    glBindTexture(GL_TEXTURE_2D, mExportOffscreenColorTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glBindRenderbuffer(GL_RENDERBUFFER, mExportOffscreenDepthRbo);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);

    glBindFramebuffer(GL_FRAMEBUFFER, mExportOffscreenFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mExportOffscreenColorTex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, mExportOffscreenDepthRbo);

    GLenum const status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(prevRbo));
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(prevUnpackBuffer));

    if (status != GL_FRAMEBUFFER_COMPLETE) {
        clearExportOffscreenFbo(true);
        return 0;
    }
    mExportOffscreenW = width;
    mExportOffscreenH = height;
    return mExportOffscreenFbo;
#else
    (void)width;
    (void)height;
    return 0;
#endif
}

void AndroidEglOverlay::presentExportOffscreenFboToDefault() {
#if defined(__ANDROID__)
    if (mExportOffscreenFbo == 0 || !onOwningContext()) return;
    int const surfaceW = mSurfaceWidth.load(std::memory_order_relaxed);
    int const surfaceH = mSurfaceHeight.load(std::memory_order_relaxed);
    if (surfaceW <= 0 || surfaceH <= 0 || mExportOffscreenW <= 0 || mExportOffscreenH <= 0) return;

    GLint     prevReadFbo = 0;
    GLint     prevDrawFbo = 0;
    GLboolean prevScissor = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);

    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, mExportOffscreenFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(
        0,
        0,
        mExportOffscreenW,
        mExportOffscreenH,
        0,
        0,
        surfaceW,
        surfaceH,
        GL_COLOR_BUFFER_BIT,
        GL_LINEAR
    );

    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
    if (prevScissor == GL_TRUE) {
        glEnable(GL_SCISSOR_TEST);
    }
#endif
}

void AndroidEglOverlay::releaseExportOffscreenFbo() {
    std::unique_lock lock(mSwapMutex);
    gExportFboReleasePending.store(true, std::memory_order_release);
    if (!isHooked() || mBackendBusy || !onOwningContext()) return;
    mBackendBusy = true;
    ExportOffscreenPass pass(this, mExportOffscreenFbo);
    lock.unlock();
    clearExportOffscreenFbo(true);
}

void AndroidEglOverlay::clearFrozenGameFrame(bool deleteGlObject) {
#if defined(__ANDROID__)
    if (deleteGlObject && mFrozenGameTex != 0) {
        glDeleteTextures(1, &mFrozenGameTex);
    }
#else
    (void)deleteGlObject;
#endif
    mFrozenGameTex      = 0;
    mFrozenGameW        = 0;
    mFrozenGameH        = 0;
    mHasFrozenGameFrame = false;
}

void AndroidEglOverlay::captureFrozenGameFrame(int width, int height) {
#if defined(__ANDROID__)
    bool const createTexture = mFrozenGameTex == 0;
    if (createTexture) {
        glGenTextures(1, &mFrozenGameTex);
        if (mFrozenGameTex == 0) {
            return;
        }
    }

    GLint prevTex     = 0;
    GLint prevReadFbo = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);

    glBindTexture(GL_TEXTURE_2D, mFrozenGameTex);
    if (createTexture) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    if (mFrozenGameW != width || mFrozenGameH != height) {
        GLint prevUnpackBuffer = 0;
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &prevUnpackBuffer);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        // The game surface's alpha is not coverage; keep the ImGui background opaque.
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, width, height, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(prevUnpackBuffer));
        mFrozenGameW = width;
        mFrozenGameH = height;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, width, height);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prevTex));
    mHasFrozenGameFrame = true;
#else
    (void)width;
    (void)height;
#endif
}

void AndroidEglOverlay::serviceCaptureRequest(int width, int height, bool beforeUiStage) {
    std::lock_guard lock(mCaptureMutex);
    if (!mCapture.pending || mCapture.beforeUi != beforeUiStage) {
        return;
    }

    mCapture.ok      = readDefaultFramebufferRgba(width, height, mCapture.rgba);
    mCapture.width   = mCapture.ok ? width : 0;
    mCapture.height  = mCapture.ok ? height : 0;
    mCapture.pending = false;
    mCapture.done    = true;
    mCaptureCv.notify_all();
}

void AndroidEglOverlay::servicePendingThumbnail(int width, int height) {
    bool     shouldCapture     = false;
    uint64_t capturedSessionId = 0;
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        shouldCapture     = mThumbnailCapturePending;
        capturedSessionId = mThumbnailRequestedSessionId;
    }
    if (!shouldCapture) return;

    std::vector<uint8_t> rgba;
    bool const ok = readThumbnailRgba(
        0, width, height, visuals::kReplayThumbnailWidth, visuals::kReplayThumbnailHeight, rgba
    );
    {
        std::lock_guard lock(mThumbnailCaptureMutex);
        if (mThumbnailCapturePending && mThumbnailRequestedSessionId == capturedSessionId && capturedSessionId != 0) {
            mThumbnailCapturedSessionId = ok ? capturedSessionId : 0;
            mThumbnailCapturePending    = false;
            mThumbnailCaptureReady      = ok;
            mThumbnailCaptureW          = ok ? width : 0;
            mThumbnailCaptureH          = ok ? height : 0;
            if (ok) mThumbnailCaptureRgba = std::move(rgba);
        }
    }
    mThumbnailCaptureCv.notify_all();
}

void AndroidEglOverlay::ensureImGuiInitialized() {
    if (!mImguiContext) {
        mImguiContext = ImGui::CreateContext();
        ImGui::SetCurrentContext(mImguiContext);
        auto& io                = ImGui::GetIO();
        io.IniFilename          = nullptr;
        io.LogFilename          = nullptr;
        io.BackendPlatformName  = "playback_android_egl";
        io.ConfigFlags         |= ImGuiConfigFlags_IsTouchScreen;

        loadReplayUIFonts();
        editor::ui::theme::apply();
        mBaseStyle            = ImGui::GetStyle();
        mHasBaseStyle         = true;
        mHasAppliedStyleScale = false;
        mLastFrameTime        = std::chrono::steady_clock::now();
    } else {
        ImGui::SetCurrentContext(mImguiContext);
    }

#if defined(__ANDROID__)
    EGLContext const currentCtx = ::eglGetCurrentContext();
    if (currentCtx == EGL_NO_CONTEXT || (mBoundEglContext && !onOwningContext())) {
        return;
    }
    if (!mImguiInitialized && ImGui_ImplOpenGL3_Init("#version 300 es")) {
        mThumbnailContextGeneration.fetch_add(1, std::memory_order_acq_rel);
        mImguiInitialized = true;
        mBoundEglContext  = currentCtx;
        std::lock_guard lock(mSwapMutex);
        mBackendThread = std::this_thread::get_id();
    }
#endif
}

float AndroidEglOverlay::resolveDisplayDensity(int width, int height) noexcept {
#if defined(__ANDROID__)
    bool const dimensionsChanged = (width != mCachedDensityWidth || height != mCachedDensityHeight);
    if (dimensionsChanged || (mCachedNativeDensity <= 0.0f && (mDensityRetryCountdown-- <= 0))) {
        float const prevDensity = mCachedNativeDensity;
        float const queried     = queryAndroidWindowMetrics(mJavaVm.load(std::memory_order_acquire)).density;
        mCachedDensityWidth     = width;
        mCachedDensityHeight    = height;
        if (queried > 0.0f) {
            mCachedNativeDensity   = queried;
            mDensityRetryCountdown = 0;
            if (std::abs(prevDensity - queried) > 0.001f) {
                log::info(
                    game::activeContext(),
                    "AndroidEglOverlay: resolved display density {:.2f} for {}x{}",
                    queried,
                    width,
                    height
                );
            }
        } else {
            mCachedNativeDensity   = 0.0f;
            mDensityRetryCountdown = 60;
        }
    }
    return mCachedNativeDensity;
#else
    (void)width;
    (void)height;
    return 0.0f;
#endif
}

void AndroidEglOverlay::refreshAndroidWindowMetrics(int width, int height) noexcept {
#if defined(__ANDROID__)
    if (mExportRenderSizeActive.load(std::memory_order_acquire)) {
        return;
    }
    uint64_t const frame         = mFrameCount.load(std::memory_order_relaxed);
    bool const     dirty         = mMetricsDirty.load(std::memory_order_acquire);
    bool const     sizeChanged   = (width != mLastMetricsSurfaceW || height != mLastMetricsSurfaceH);
    bool const     periodicCheck = (frame - mLastMetricsQueryFrame) >= 120u;
    if (!dirty && !sizeChanged && !periodicCheck) {
        return;
    }

    mMetricsDirty.store(false, std::memory_order_release);
    mLastMetricsSurfaceW   = width;
    mLastMetricsSurfaceH   = height;
    mLastMetricsQueryFrame = frame;

    auto const snapshot = queryAndroidWindowMetrics(mJavaVm.load(std::memory_order_acquire));
    if (snapshot.density > 0.0f) {
        float const prevDensity = mCachedNativeDensity;
        mCachedNativeDensity    = snapshot.density;
        mCachedDensityWidth     = width;
        mCachedDensityHeight    = height;
        mDensityRetryCountdown  = 0;
        if (std::abs(prevDensity - snapshot.density) > 0.001f) {
            log::info(
                game::activeContext(),
                "AndroidEglOverlay: resolved display density {:.2f} for {}x{}",
                snapshot.density,
                width,
                height
            );
        }
    }
    setFontScale(snapshot.fontScale);
    if (snapshot.hasSafeArea) {
        setSafeAreaInsets(
            snapshot.safeArea.left,
            snapshot.safeArea.top,
            snapshot.safeArea.right,
            snapshot.safeArea.bottom
        );
    }
#else
    (void)width;
    (void)height;
#endif
}

void AndroidEglOverlay::resetSoftKeyboard() {
    std::unique_lock            lock(mKeyboardMutex);
    [[maybe_unused]] bool const wasShown = std::exchange(mSoftKeyboardShown, false);
    mSoftKeyboardNumericMode             = false;
    mNumericSoftKeyboardRequested        = false;
    mLastImeHeightPollTime               = {};
    mSoftKeyboardHeightPx                = 0;
    AndroidInputBridge::instance().setSoftKeyboardActive(false);
    playback::editor::input::setUiKeyboardCaptured(false);
    lock.unlock();
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (wasShown) pl::input::hideKeyboard();
#endif
}

void AndroidEglOverlay::updateSoftKeyboard(bool wantText, bool autoShow, int height, uint64_t generation) {
    auto const stale = [this, generation] {
        return mPaused.load(std::memory_order_acquire) || !isHooked()
            || mEglGeneration.load(std::memory_order_acquire) != generation;
    };
    std::unique_lock lock(mKeyboardMutex);
    if (stale()) return;
    bool const numeric = mNumericSoftKeyboardRequested;
    playback::editor::input::setUiKeyboardCaptured(wantText || numeric);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    bool const show   = (autoShow && wantText) || numeric;
    bool const change = show != mSoftKeyboardShown || (show && numeric != mSoftKeyboardNumericMode);
    if (change) {
        mSoftKeyboardShown       = show;
        mSoftKeyboardNumericMode = numeric;
        mLastImeHeightPollTime   = {};
        mSoftKeyboardHeightPx    = 0;
        AndroidInputBridge::instance().setSoftKeyboardActive(show);
    }
    auto const now  = std::chrono::steady_clock::now();
    bool const poll = show && (change || now - mLastImeHeightPollTime >= std::chrono::milliseconds(100));
    if (poll) mLastImeHeightPollTime = now;
    lock.unlock();

    AndroidJniBridge bridge(mJavaVm.load(std::memory_order_acquire));
    if (change) {
        (void)bridge.configureSoftKeyboardInputType(numeric);
        if (!show) {
            pl::input::hideKeyboard();
            return;
        }
        if (stale()) return;
        pl::input::showKeyboard();
        // Pause may have hidden the IME while the unlocked show was in flight.
        if (stale()) {
            pl::input::hideKeyboard();
            return;
        }
    }
    if (poll) {
        int const imeHeight = bridge.querySoftKeyboardHeightPx(height);
        lock.lock();
        if (!stale() && mSoftKeyboardShown) mSoftKeyboardHeightPx = std::max(0, imeHeight);
    }
#else
    (void)autoShow;
    (void)height;
#endif
}

void AndroidEglOverlay::renderImGuiFrame(int width, int height, bool seekFrozen, uint64_t generation) {
#if defined(__ANDROID__)
    FrameRenderCallback cb;
    {
        std::lock_guard lock(mCallbackMutex);
        cb = mFrameRenderCallback;
    }
    if (!cb) {
        return;
    }

    ensureImGuiInitialized();
    if (!mImguiInitialized || !onOwningContext()) {
        return;
    }

    float const w             = static_cast<float>(width);
    float const h             = static_cast<float>(height);
    bool const  exportResized = mExportRenderSizeActive.load(std::memory_order_acquire);
    int         nativeW       = width;
    int         nativeH       = height;
    if (!exportResized) {
        mNativeWindowWidth.store(width, std::memory_order_relaxed);
        mNativeWindowHeight.store(height, std::memory_order_relaxed);
    } else {
        int const cachedW = mNativeWindowWidth.load(std::memory_order_relaxed);
        int const cachedH = mNativeWindowHeight.load(std::memory_order_relaxed);
        if (cachedW > 0 && cachedH > 0) {
            nativeW = cachedW;
            nativeH = cachedH;
        }
    }
    float const nativeWidth   = static_cast<float>(nativeW);
    float const nativeHeight  = static_cast<float>(nativeH);
    float const scaleX        = nativeW > 0 ? w / nativeWidth : 1.0f;
    float const scaleY        = nativeH > 0 ? h / nativeHeight : 1.0f;
    float const resizeScale   = std::min(scaleX, scaleY);
    float const nativeDensity = resolveDisplayDensity(nativeW, nativeH);
    float const gameGuiScale  = AndroidGameRuntime::instance().gameGuiScale();
    float const dpiScale = editor::ui::resolveDisplayDpiScale(nativeDensity, nativeWidth, nativeHeight) * resizeScale;
    float const effectiveBaseScale =
        editor::ui::resolveAndroidBaseUiScale(nativeDensity, gameGuiScale, nativeWidth, nativeHeight) * resizeScale;
    float const customScale = editor::ui::currentCustomUiScaleFactor();
    float const requestedScale =
        customScale > 0.0f
            ? std::clamp(effectiveBaseScale * core::ui::clampUiScaleFactor(customScale), 0.75f, 5.5f)
            : editor::ui::calculateDensityUiScale(editor::ui::currentUiScaleTier(), effectiveBaseScale);
    AndroidInputBridge::instance().setCoordinateScale(scaleX, scaleY);

    auto& io                   = ImGui::GetIO();
    io.DisplaySize             = ImVec2(w, h);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);

    auto const  now = std::chrono::steady_clock::now();
    float const dt  = std::chrono::duration<float>(now - mLastFrameTime).count();
    mLastFrameTime  = now;
    io.DeltaTime    = std::clamp(dt, 1.0f / 240.0f, 0.25f);

    bool const drainedPointerActive =
        AndroidInputBridge::instance().drainFrameToImGui(io, w, h, dpiScale, monotonicNowMs());
    bool const anyMouseReleased = ImGui::IsMouseReleased(ImGuiMouseButton_Left)
                               || ImGui::IsMouseReleased(ImGuiMouseButton_Right)
                               || ImGui::IsMouseReleased(ImGuiMouseButton_Middle);
    bool const anyPointerActive = drainedPointerActive || ImGui::IsAnyMouseDown() || anyMouseReleased;

    static core::ui::InputCapabilities sEffectiveInputCaps{};
    if (!mHasAppliedStyleScale || !anyPointerActive) {
        sEffectiveInputCaps = core::ui::globalInputModeTracker().capabilities();
    }

    core::ui::DisplayMetrics dm{};
    dm.framebufferWidth  = w;
    dm.framebufferHeight = h;
    dm.dpiScale          = dpiScale;
    dm.fontScale         = fontScale();
    dm.setInputCapabilities(sEffectiveInputCaps);
    dm.preference          = editor::ui::currentLayoutPreference();
    dm.safeArea            = safeAreaInsets();
    float const safeW      = w - dm.safeArea.left - dm.safeArea.right;
    float const safeH      = h - dm.safeArea.top - dm.safeArea.bottom;
    float const shellScale = editor::ui::resolveCompactShellScale(requestedScale, safeW, safeH);
    float const uiScale    = std::min(requestedScale, shellScale * 1.45f);
    dm.userScale           = uiScale;
    auto const uiMetrics   = core::ui::buildUiMetrics(dm, uiScale);
    editor::ui::setCurrentDisplayMetrics(dm);
    editor::ui::setCurrentUiMetrics(uiMetrics);
    editor::ui::metrics::setActiveUiMetrics(uiMetrics);

    bool const isTouch = uiMetrics.isTouch();
    if (isTouch) {
        io.ConfigFlags |= ImGuiConfigFlags_IsTouchScreen;
    } else {
        io.ConfigFlags &= ~ImGuiConfigFlags_IsTouchScreen;
    }

    auto& style = ImGui::GetStyle();
    if (!mHasBaseStyle) {
        mBaseStyle    = style;
        mHasBaseStyle = true;
    }
    bool const styleNeedsUpdate = !mHasAppliedStyleScale || std::abs(mLastStyledDpiScale - dpiScale) > 0.001f
                               || std::abs(mLastStyledUiScale - uiScale) > 0.001f || mLastStyledIsTouch != isTouch;
    if (styleNeedsUpdate) {
        style = mBaseStyle;
        style.ScaleAllSizes(uiScale);
        style.TouchExtraPadding = isTouch ? ImVec2(6.0f * dpiScale, 6.0f * dpiScale) : ImVec2(0.0f, 0.0f);
        mLastStyledDpiScale     = dpiScale;
        mLastStyledUiScale      = uiScale;
        mLastStyledIsTouch      = isTouch;
        mHasAppliedStyleScale   = true;
    }
    style.FontSizeBase  = editor::ui::kBaseFontSize;
    style.FontScaleMain = uiScale * dm.effectiveFontScale();

    mThumbnailBudget.beginFrame();
    mThumbnailLoader.beginFrame();
    ImGui_ImplOpenGL3_NewFrame();
    ImGui::NewFrame();

    if (seekFrozen && mHasFrozenGameFrame && mFrozenGameTex != 0) {
        ImGui::GetBackgroundDrawList()->AddImage(
            ImTextureRef(static_cast<ImTextureID>(mFrozenGameTex)),
            {0.0f, 0.0f},
            io.DisplaySize,
            {0.0f, 1.0f},
            {1.0f, 0.0f}
        );
    }

    {
        playback::ui::FrameScope uiFrame(dm, uiMetrics);
        cb(width, height, dpiScale);
    }

    updateSoftKeyboard(io.WantTextInput, uiMetrics.autoSoftKeyboard, height, generation);

    ImGui::Render();
    mThumbnailLoader.endFrame();

    GLint     prevDrawFbo = 0;
    GLint     prevReadFbo = 0;
    GLboolean prevColorMask[4]{GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFbo);
    glGetBooleanv(GL_COLOR_WRITEMASK, prevColorMask);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

    glColorMask(prevColorMask[0], prevColorMask[1], prevColorMask[2], prevColorMask[3]);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(prevDrawFbo));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(prevReadFbo));
#else
    (void)width;
    (void)height;
    (void)seekFrozen;
    (void)generation;
#endif
}

unsigned int AndroidEglOverlay::onEglSwapBuffers(void* dpy, void* surface) {
    // Count callers waiting for admission too. After unhook they use the restored entry point.
    ++mActiveDetourDepth;
    std::unique_lock lock(mSwapMutex);
    DetourDepthGuard depthGuard{lock, mSwapCv, mActiveDetourDepth, mSwapAttached ? &mTrampolineLeases : nullptr};
    if (!mSwapAttached) {
        auto const restored = reinterpret_cast<EglSwapBuffersFn>(mSwapTarget);
        lock.unlock();
        return restored ? restored(dpy, surface) : 0u;
    }
    ++mTrampolineLeases;
    serviceBackendTeardown(lock);
#if defined(__ANDROID__)
    auto generation = mEglGeneration.load(std::memory_order_acquire);
#endif
    auto orig = reinterpret_cast<EglSwapBuffersFn>(loadOrigPtr(mOrigEglSwapBuffers));
    if (mBackendBusy || !mHooked.load(std::memory_order_acquire) || mPaused.load(std::memory_order_acquire)) {
        lock.unlock();
        return orig ? orig(dpy, surface) : 0u;
    }
    mBackendBusy = true;
    lock.unlock();

#if defined(__ANDROID__)
    EGLint           w          = 0;
    EGLint           h          = 0;
    EGLDisplay const eglDpy     = static_cast<EGLDisplay>(dpy);
    EGLSurface const eglSurf    = static_cast<EGLSurface>(surface);
    EGLContext const currentCtx = ::eglGetCurrentContext();
    bool const validSurface     = currentCtx != EGL_NO_CONTEXT && eglDpy != EGL_NO_DISPLAY && eglSurf != EGL_NO_SURFACE
                           && ::eglGetCurrentDisplay() == eglDpy && ::eglGetCurrentSurface(EGL_DRAW) == eglSurf
                           && ::eglQuerySurface(eglDpy, eglSurf, EGL_WIDTH, &w) == EGL_TRUE && w > 0
                           && ::eglQuerySurface(eglDpy, eglSurf, EGL_HEIGHT, &h) == EGL_TRUE && h > 0;
    if (!validSurface) {
        invalidateEglReadiness();
        serviceThumbnailRgba(0, 0);
    } else {
        // Only a validated draw surface can take over the serialized backend.
        releaseRetiredFbos(currentCtx);
        if (mBoundEglContext != EGL_NO_CONTEXT && currentCtx != mBoundEglContext) {
            shutdownImGui();
            // Account only for our own invalidation, never a concurrent pause/uninstall.
            ++generation;
        } else if (currentCtx == mBoundEglContext) {
            // EGL permits the same context to migrate between render threads.
            {
                std::lock_guard ownerLock(mSwapMutex);
                mBackendThread = std::this_thread::get_id();
            }
            if (gExportFboReleasePending.load(std::memory_order_acquire)) clearExportOffscreenFbo(true);
        }
        mSurfaceWidth.store(w, std::memory_order_relaxed);
        mSurfaceHeight.store(h, std::memory_order_relaxed);
        refreshAndroidWindowMetrics(w, h);
        bool const contextRebound = (currentCtx != mBoundEglContext);
        if (contextRebound || mMaxRenderTargetSize.load(std::memory_order_relaxed) <= 0) {
            GLint maxTex = 0;
            GLint maxRbo = 0;
            glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
            glGetIntegerv(GL_MAX_RENDERBUFFER_SIZE, &maxRbo);
            int const limit = std::min(maxTex, maxRbo);
            if (limit > 0) {
                mMaxRenderTargetSize.store(limit, std::memory_order_relaxed);
            }
        }

        serviceThumbnailRgba(w, h);
        servicePendingThumbnail(w, h);
        serviceCaptureRequest(w, h, true);
        bool const seekFrozen = mc::isSeekDisplayFrozen();
        if (!mSeekFreezeCaptureArmed.load(std::memory_order_acquire)) {
            mHasFrozenGameFrame = false;
        } else if (!seekFrozen && currentCtx == mBoundEglContext) {
            captureFrozenGameFrame(w, h);
        }
        renderImGuiFrame(w, h, seekFrozen, generation);
        serviceCaptureRequest(w, h, false);
    }
#endif

    mFrameCount.fetch_add(1, std::memory_order_relaxed);
    lock.lock();
    mBackendBusy = false;
    mSwapCv.notify_all();
    serviceBackendTeardown(lock);
    lock.unlock();
    auto const result = orig ? orig(dpy, surface) : 0u;
#if defined(__ANDROID__)
    if (validSurface && generation == mEglGeneration.load(std::memory_order_acquire)) {
        if (result == EGL_TRUE) {
            mReadyEglGeneration.store(generation, std::memory_order_release);
        } else {
            invalidateEglReadiness();
            serviceThumbnailRgba(0, 0);
        }
    }
#endif
    return result;
}

} // namespace playback::platform::android

#if defined(PLAYBACK_ANDROID_PRELOADER)

namespace playback::editor::graphics {

IOverlayRenderer& overlayRenderer() { return platform::android::AndroidEglOverlay::instance(); }

bool isTimelineRenderingEnabled() { return platform::android::AndroidEglOverlay::instance().isHooked(); }

} // namespace playback::editor::graphics

#endif // defined(PLAYBACK_ANDROID_PRELOADER)
