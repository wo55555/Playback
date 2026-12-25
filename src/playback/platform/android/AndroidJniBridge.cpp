#include "AndroidJniBridge.h"

#include <system_error>

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <jni.h>

#include <cmath>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>
#endif

namespace playback::platform::android {
namespace fs = std::filesystem;

AndroidJniBridge& AndroidJniBridge::instance() noexcept {
    static AndroidJniBridge bridge;
    return bridge;
}

AndroidJniBridge::AndroidJniBridge(void* javaVm) noexcept : mJavaVm(javaVm) {}
AndroidJniBridge::AndroidJniBridge(AndroidJniBridge&& other) noexcept : mJavaVm(other.mJavaVm.exchange(nullptr)) {}
AndroidJniBridge& AndroidJniBridge::operator=(AndroidJniBridge&& other) noexcept {
    if (this != &other) setJavaVm(other.mJavaVm.exchange(nullptr));
    return *this;
}
void AndroidJniBridge::setJavaVm(void* javaVm) noexcept { mJavaVm.store(javaVm); }

#if defined(__ANDROID__)
namespace {
bool clearException(JNIEnv* env) {
    if (!env || !env->ExceptionCheck()) return false;
    env->ExceptionClear();
    return true;
}

JavaVM* findVm() {
    using GetVMs = jint (*)(JavaVM**, jsize, jsize*);
    for (auto name : {"", "libnativehelper.so", "libart.so"}) {
        void* handle = *name ? dlopen(name, RTLD_NOW | RTLD_NOLOAD) : RTLD_DEFAULT;
        if (*name && !handle) continue;
        auto    getVMs = reinterpret_cast<GetVMs>(dlsym(handle, "JNI_GetCreatedJavaVMs"));
        JavaVM* vm{};
        jsize   count{};
        bool    ok = getVMs && getVMs(&vm, 1, &count) == JNI_OK && count > 0;
        if (*name) dlclose(handle);
        if (ok && vm) return vm;
    }
    return nullptr;
}

struct DeleteLocal {
    JNIEnv* env{};
    void    operator()(jobject ref) const {
        env->DeleteLocalRef(ref);
        clearException(env);
    }
};
using JniLocalRef = std::unique_ptr<std::remove_pointer_t<jobject>, DeleteLocal>;

struct JniEnvScope {
    JavaVM* vm;
    JNIEnv* env{};
    bool    attached{};
    explicit JniEnvScope(void* supplied) : vm(supplied ? static_cast<JavaVM*>(supplied) : findVm()) {
        if (!vm) return;
        auto status = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
        if (status == JNI_EDETACHED) attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
        if (status != JNI_OK && !attached) env = nullptr;
        clearException(env);
    }
    JniEnvScope(JniEnvScope const&)            = delete;
    JniEnvScope& operator=(JniEnvScope const&) = delete;
    ~JniEnvScope() {
        clearException(env);
        if (attached) vm->DetachCurrentThread();
    }

    // Check before the next JNI operation, including when a lookup returns null.
    template <class T>
    T checked(T value) const {
        return clearException(env) ? T{} : value;
    }
    JniLocalRef local(jobject value) const { return {checked(value), DeleteLocal{env}}; }
    JniLocalRef type(char const* name) const { return local(env->FindClass(name)); }
    jmethodID   method(jobject obj, char const* name, char const* sig) const {
        if (!obj) return nullptr;
        auto cls = local(env->GetObjectClass(obj));
        return cls ? checked(env->GetMethodID(static_cast<jclass>(cls.get()), name, sig)) : nullptr;
    }
    JniLocalRef call(jobject obj, char const* name, char const* sig, auto... args) const {
        auto id = method(obj, name, sig);
        return local(id ? env->CallObjectMethod(obj, id, args...) : nullptr);
    }
    bool invoke(jobject obj, char const* name, char const* sig, auto... args) const {
        auto id = method(obj, name, sig);
        if (!id) return false;
        env->CallVoidMethod(obj, id, args...);
        return !clearException(env);
    }
    JniLocalRef callStatic(JniLocalRef const& type, char const* name, char const* sig, auto... args) const {
        auto cls = static_cast<jclass>(type.get());
        auto id  = cls ? checked(env->GetStaticMethodID(cls, name, sig)) : nullptr;
        return local(id ? env->CallStaticObjectMethod(cls, id, args...) : nullptr);
    }
    JniLocalRef make(char const* name, char const* sig, auto... args) const {
        auto ref = type(name);
        auto cls = static_cast<jclass>(ref.get());
        auto id  = cls ? checked(env->GetMethodID(cls, "<init>", sig)) : nullptr;
        return local(id ? env->NewObject(cls, id, args...) : nullptr);
    }
    jfieldID fieldId(jobject obj, char const* name, char const* sig) const {
        if (!obj) return nullptr;
        auto cls = local(env->GetObjectClass(obj));
        return cls ? checked(env->GetFieldID(static_cast<jclass>(cls.get()), name, sig)) : nullptr;
    }
    JniLocalRef field(jobject obj, char const* name, char const* sig) const {
        auto id = fieldId(obj, name, sig);
        return local(id ? env->GetObjectField(obj, id) : nullptr);
    }
    jsize size(jobject array) const { return array ? checked(env->GetArrayLength(static_cast<jarray>(array))) : 0; }
    JniLocalRef at(jobject array, jsize i) const {
        return local(env->GetObjectArrayElement(static_cast<jobjectArray>(array), i));
    }
    JniLocalRef ascii(char const* s) const { return local(env->NewStringUTF(s)); }
    // JNI's modified UTF-8 cannot represent arbitrary UTF-8 paths or embedded NULs directly.
    JniLocalRef text(std::string_view s) const {
        if (s.size() > std::numeric_limits<jsize>::max()) return {};
        auto n     = static_cast<jsize>(s.size());
        auto bytes = local(env->NewByteArray(n));
        if (!bytes) return {};
        if (n)
            env->SetByteArrayRegion(
                static_cast<jbyteArray>(bytes.get()),
                0,
                n,
                reinterpret_cast<jbyte const*>(s.data())
            );
        if (clearException(env)) return {};
        return make("java/lang/String", "([BLjava/lang/String;)V", bytes.get(), ascii("UTF-8").get());
    }
    std::string utf8(JniLocalRef const& str) const {
        auto        bytes = call(str.get(), "getBytes", "(Ljava/lang/String;)[B", ascii("UTF-8").get());
        auto        n     = size(bytes.get());
        std::string out(n, '\0');
        if (n)
            env->GetByteArrayRegion(static_cast<jbyteArray>(bytes.get()), 0, n, reinterpret_cast<jbyte*>(out.data()));
        if (clearException(env)) out.clear();
        return out;
    }
};

JniLocalRef context(JniEnvScope const& j) {
    auto cls    = j.type("android/app/ActivityThread");
    auto thread = j.callStatic(cls, "currentActivityThread", "()Landroid/app/ActivityThread;");
    auto map    = j.field(thread.get(), "mActivities", "Landroid/util/ArrayMap;");
    if (!map) map = j.field(thread.get(), "mActivities", "Ljava/util/Map;");
    auto callInterface = [&](jobject obj, char const* interfaceName, char const* name, char const* sig) -> JniLocalRef {
        if (!obj) return {};
        auto type = j.type(interfaceName);
        if (!type) return {};
        auto id = j.checked(j.env->GetMethodID(static_cast<jclass>(type.get()), name, sig));
        return j.local(id ? j.env->CallObjectMethod(obj, id) : nullptr);
    };
    auto        values  = callInterface(map.get(), "java/util/Map", "values", "()Ljava/util/Collection;");
    auto        records = callInterface(values.get(), "java/util/Collection", "toArray", "()[Ljava/lang/Object;");
    JniLocalRef fallbackActivity;
    for (jsize i = 0, n = j.size(records.get()); i < n; ++i) {
        auto record   = j.at(records.get(), i);
        auto activity = j.field(record.get(), "activity", "Landroid/app/Activity;");
        if (!activity) continue;
        auto       paused   = j.fieldId(record.get(), "paused", "Z");
        bool const inactive = paused && j.checked(j.env->GetBooleanField(record.get(), paused));
        if (!inactive) return activity;
        if (!fallbackActivity) fallbackActivity = std::move(activity);
    }
    if (fallbackActivity) return fallbackActivity;
    return j.callStatic(cls, "currentApplication", "()Landroid/app/Application;");
}

fs::path filePath(JniEnvScope const& j, JniLocalRef const& file) {
    return j.utf8(j.call(file.get(), "getAbsolutePath", "()Ljava/lang/String;"));
}
fs::path externalStorage(JniEnvScope const& j) {
    return filePath(
        j,
        j.callStatic(j.type("android/os/Environment"), "getExternalStorageDirectory", "()Ljava/io/File;")
    );
}

JniLocalRef providerUri(JniEnvScope const& j, jobject ctx, jobject pm, jobject path) {
    auto           pkg          = j.call(ctx, "getPackageName", "()Ljava/lang/String;");
    constexpr jint getProviders = 0x8; // PackageManager.GET_PROVIDERS
    auto           info =
        j.call(pm, "getPackageInfo", "(Ljava/lang/String;I)Landroid/content/pm/PackageInfo;", pkg.get(), getProviders);
    auto providers = j.field(info.get(), "providers", "[Landroid/content/pm/ProviderInfo;");
    auto file      = j.make("java/io/File", "(Ljava/lang/String;)V", path);
    // Native threads have the boot loader, not necessarily the application's loader.
    auto loader = j.call(ctx, "getClassLoader", "()Ljava/lang/ClassLoader;");
    for (jsize i = 0, n = j.size(providers.get()); i < n; ++i) {
        auto provider = j.at(providers.get(), i);
        auto name     = j.utf8(j.field(provider.get(), "name", "Ljava/lang/String;"));
        if (name.find("FileProvider") == std::string::npos) continue;
        auto authorities = j.utf8(j.field(provider.get(), "authority", "Ljava/lang/String;"));
        for (auto cls : {"androidx.core.content.FileProvider", "android.support.v4.content.FileProvider"}) {
            auto impl = j.call(loader.get(), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;", j.ascii(cls).get());
            if (!impl) continue;
            for (std::string_view rest{authorities}; !rest.empty();) {
                auto end       = rest.find(';');
                auto authority = j.text(rest.substr(0, end));
                auto uri       = j.callStatic(
                    impl,
                    "getUriForFile",
                    "(Landroid/content/Context;Ljava/lang/String;Ljava/io/File;)Landroid/net/Uri;",
                    ctx,
                    authority.get(),
                    file.get()
                );
                if (uri) return uri;
                if (end == rest.npos) break;
                rest.remove_prefix(end + 1);
            }
        }
    }
    return {};
}

JniLocalRef mediaUri(JniEnvScope const& j, jobject resolver, jobject path) {
    auto base = j.callStatic(
        j.type("android/provider/MediaStore$Files"),
        "getContentUri",
        "(Ljava/lang/String;)Landroid/net/Uri;",
        j.ascii("external").get()
    );
    auto strings = j.type("java/lang/String");
    if (!strings || !base || !path) return {};
    auto cls       = static_cast<jclass>(strings.get());
    auto columns   = j.local(j.env->NewObjectArray(1, cls, j.ascii("_id").get()));
    auto args      = j.local(j.env->NewObjectArray(1, cls, path));
    auto selection = j.ascii("_data = ?");
    if (!columns || !args || !selection) return {};
    auto cursor = j.call(
        resolver,
        "query",
        "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;"
        "[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;",
        base.get(),
        columns.get(),
        selection.get(),
        args.get(),
        nullptr
    );
    auto  first = j.method(cursor.get(), "moveToFirst", "()Z");
    auto  getId = j.method(cursor.get(), "getLong", "(I)J");
    jlong id    = -1;
    if (first && getId && j.checked(j.env->CallBooleanMethod(cursor.get(), first))) {
        id = j.env->CallLongMethod(cursor.get(), getId, 0);
        if (clearException(j.env)) id = -1;
    }
    j.invoke(cursor.get(), "close", "()V");
    if (id < 0) return {};
    return j.callStatic(
        j.type("android/content/ContentUris"),
        "withAppendedId",
        "(Landroid/net/Uri;J)Landroid/net/Uri;",
        base.get(),
        id
    );
}

bool openPath(JniEnvScope const& j, fs::path const& path, bool directory) {
    auto           ctx    = context(j);
    auto           pm     = j.call(ctx.get(), "getPackageManager", "()Landroid/content/pm/PackageManager;");
    auto           action = j.ascii(directory ? "android.intent.action.VIEW" : "android.intent.action.SEND");
    auto           intent = j.make("android/content/Intent", "(Ljava/lang/String;)V", action.get());
    constexpr jint flags  = 0x10000000 | 1; // FLAG_ACTIVITY_NEW_TASK | FLAG_GRANT_READ_URI_PERMISSION
    if (!ctx || !j.call(intent.get(), "addFlags", "(I)Landroid/content/Intent;", flags)) return false;
    if (directory) {
        std::error_code ec;
        auto            root = externalStorage(j);
        if (root.empty()) return false;
        auto rel = fs::relative(path, root, ec);
        if (ec || rel.empty() || rel.is_absolute() || *rel.begin() == "..") return false;
        auto docId = j.text(rel == "." ? "primary:" : "primary:" + rel.generic_string());
        auto uri   = j.callStatic(
            j.type("android/provider/DocumentsContract"),
            "buildDocumentUri",
            "(Ljava/lang/String;Ljava/lang/String;)Landroid/net/Uri;",
            j.ascii("com.android.externalstorage.documents").get(),
            docId.get()
        );
        if (!uri
            || !j.call(
                intent.get(),
                "setDataAndType",
                "(Landroid/net/Uri;Ljava/lang/String;)Landroid/content/Intent;",
                uri.get(),
                j.ascii("vnd.android.document/directory").get()
            ))
            return false;
        if (!j.call(
                intent.get(),
                "resolveActivity",
                "(Landroid/content/pm/PackageManager;)Landroid/content/ComponentName;",
                pm.get()
            ))
            return false;
    } else {
        auto resolver = j.call(ctx.get(), "getContentResolver", "()Landroid/content/ContentResolver;");
        auto file     = j.text(path.native());
        auto uri      = providerUri(j, ctx.get(), pm.get(), file.get());
        if (!uri) uri = mediaUri(j, resolver.get(), file.get());
        if (j.utf8(j.call(uri.get(), "getScheme", "()Ljava/lang/String;")) != "content") return false;
        auto mime = j.call(resolver.get(), "getType", "(Landroid/net/Uri;)Ljava/lang/String;", uri.get());
        if (!mime)
            mime = j.callStatic(
                j.type("java/net/URLConnection"),
                "guessContentTypeFromName",
                "(Ljava/lang/String;)Ljava/lang/String;",
                file.get()
            );
        if (!mime) mime = j.ascii("application/octet-stream");
        if (!j.call(intent.get(), "setType", "(Ljava/lang/String;)Landroid/content/Intent;", mime.get())
            || !j.call(
                intent.get(),
                "putExtra",
                "(Ljava/lang/String;Landroid/os/Parcelable;)Landroid/content/Intent;",
                j.ascii("android.intent.extra.STREAM").get(),
                uri.get()
            ))
            return false;
        intent = j.callStatic(
            j.type("android/content/Intent"),
            "createChooser",
            "(Landroid/content/Intent;Ljava/lang/CharSequence;)Landroid/content/Intent;",
            intent.get(),
            nullptr
        );
        if (!j.call(intent.get(), "addFlags", "(I)Landroid/content/Intent;", flags)) return false;
    }
    return j.invoke(ctx.get(), "startActivity", "(Landroid/content/Intent;)V", intent.get());
}
} // namespace
#endif

std::vector<core::ui::FileBrowserRoot> AndroidJniBridge::queryStorageRoots(
    fs::path const& /*modDir*/,
    fs::path const& dataDir,
    fs::path const& exportRootDir
) const {
    std::vector<core::ui::FileBrowserRoot> roots;
    auto                                   add = [&](char const* label, fs::path const& path) {
        std::error_code ec;
        if (path.empty() || !fs::is_directory(path, ec)) return;
        for (auto const& root : roots) {
            if (root.path == path || fs::equivalent(root.path, path, ec)) return;
        }
        roots.push_back({label, path});
    };
    if (!dataDir.empty()) add("Replays", dataDir / "replays");
    add("Exports", exportRootDir);
    add("Playback", dataDir);
#if defined(__ANDROID__)
    JniEnvScope j(mJavaVm.load());
    if (!j.env) return roots;
    auto ctx = context(j);
    add("App Files",
        filePath(j, j.call(ctx.get(), "getExternalFilesDir", "(Ljava/lang/String;)Ljava/io/File;", nullptr)));
    auto environment = j.type("android/os/Environment");
    auto publicDir   = [&](char const* label, char const* field) {
        auto cls = static_cast<jclass>(environment.get());
        auto id  = cls ? j.checked(j.env->GetStaticFieldID(cls, field, "Ljava/lang/String;")) : nullptr;
        if (!id) return;
        auto dir = j.local(j.env->GetStaticObjectField(cls, id));
        if (dir)
            add(label,
                filePath(
                    j,
                    j.callStatic(
                        environment,
                        "getExternalStoragePublicDirectory",
                        "(Ljava/lang/String;)Ljava/io/File;",
                        dir.get()
                    )
                ));
    };
    publicDir("Downloads", "DIRECTORY_DOWNLOADS");
    publicDir("Movies", "DIRECTORY_MOVIES");
    publicDir("Music", "DIRECTORY_MUSIC");
    add("Storage", externalStorage(j));
#endif
    return roots;
}

RevealResult AndroidJniBridge::revealPath(fs::path const& path) const {
    std::error_code ec;
    auto            status = fs::status(path, ec);
    if (!fs::exists(status)) return {RevealOutcome::Failed, "Path does not exist"};
#if defined(__ANDROID__)
    JniEnvScope j(mJavaVm.load());
    if (j.env && (fs::is_regular_file(status) || fs::is_directory(status))
        && openPath(j, path, fs::is_directory(status)))
        return {RevealOutcome::OpenedSystemIntent, path.native()};
    (void)copyTextToClipboard(path.native());
    return {RevealOutcome::CopiedPathFallback, path.native()};
#else
    return {};
#endif
}

bool AndroidJniBridge::copyTextToClipboard(std::string_view text) const {
#if defined(__ANDROID__)
    JniEnvScope j(mJavaVm.load());
    if (!j.env) return false;
    auto ctx = context(j);
    auto manager =
        j.call(ctx.get(), "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", j.ascii("clipboard").get());
    auto value = j.text(text);
    if (!manager || !value) return false;
    auto clip = j.callStatic(
        j.type("android/content/ClipData"),
        "newPlainText",
        "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;",
        j.ascii("Playback Path").get(),
        value.get()
    );
    return clip && j.invoke(manager.get(), "setPrimaryClip", "(Landroid/content/ClipData;)V", clip.get());
#else
    (void)text;
    return false;
#endif
}

bool AndroidJniBridge::configureSoftKeyboardInputType(bool numericOnly) const {
#if defined(__ANDROID__)
    JniEnvScope j(mJavaVm.load());
    if (!j.env) return false;
    auto ctx = context(j);
    if (!ctx) return false;

    constexpr jint kTypeClassText    = 0x00000001;
    constexpr jint kTypeClassNumber  = 0x00000002;
    constexpr jint kPreloaderDefault = 0x00080091;
    auto           input             = j.field(
        ctx.get(),
        "preloaderTextInput",
        "Lorg/levimc/launcher/core/minecraft/MinecraftActivity$PreloaderTextInput;"
    );
    if (input) {
        return j.invoke(input.get(), "setRawInputType", "(I)V", numericOnly ? kTypeClassNumber : kPreloaderDefault);
    }
    constexpr jint kImeActionDone = 0x00000006;
    // IME_FLAG_NO_EXTRACT_UI | IME_FLAG_NO_FULLSCREEN
    constexpr jint kImeOptions = 0x10000000 | 0x02000000;
    jint const     inputType   = numericOnly ? kTypeClassNumber : kTypeClassText;
    return j.invoke(ctx.get(), "setImeEditorInfoFields", "(III)V", inputType, kImeActionDone, kImeOptions);
#else
    (void)numericOnly;
    return false;
#endif
}

int AndroidJniBridge::querySoftKeyboardHeightPx(int surfaceHeightPx) const {
#if defined(__ANDROID__)
    JniEnvScope j(mJavaVm.load());
    if (!j.env) return 0;
    auto ctx = context(j);
    if (!ctx) return 0;

    auto window    = j.call(ctx.get(), "getWindow", "()Landroid/view/Window;");
    auto decorView = j.call(window.get(), "getDecorView", "()Landroid/view/View;");
    if (!decorView) return 0;

    auto       getHeight   = j.method(decorView.get(), "getHeight", "()I");
    jint const decorHeight = getHeight ? j.checked(j.env->CallIntMethod(decorView.get(), getHeight)) : 0;
    int        imePx       = 0;
    auto       rootInsets  = j.call(decorView.get(), "getRootWindowInsets", "()Landroid/view/WindowInsets;");
    if (rootInsets) {
        auto typeClsRef = j.type("android/view/WindowInsets$Type");
        auto typeCls    = static_cast<jclass>(typeClsRef.get());
        auto imeMethod  = typeCls ? j.checked(j.env->GetStaticMethodID(typeCls, "ime", "()I")) : nullptr;
        if (imeMethod) {
            jint const imeMask = j.env->CallStaticIntMethod(typeCls, imeMethod);
            if (!clearException(j.env)) {
                auto insets = j.call(rootInsets.get(), "getInsets", "(I)Landroid/graphics/Insets;", imeMask);
                if (insets) {
                    auto bottomField = j.fieldId(insets.get(), "bottom", "I");
                    if (bottomField) {
                        jint const bottom = j.env->GetIntField(insets.get(), bottomField);
                        if (!clearException(j.env) && bottom > 0) imePx = bottom;
                    }
                }
            }
        }
    }

    if (imePx == 0 && decorHeight > 0) {
        auto rect = j.make("android/graphics/Rect", "()V");
        if (!rect) return 0;
        if (!j.invoke(decorView.get(), "getWindowVisibleDisplayFrame", "(Landroid/graphics/Rect;)V", rect.get()))
            return 0;

        auto rectBottomField = j.fieldId(rect.get(), "bottom", "I");
        if (!rectBottomField) return 0;
        jint const rectBottom = j.env->GetIntField(rect.get(), rectBottomField);
        if (clearException(j.env)) return 0;

        jint const diff = decorHeight - rectBottom;
        if (diff > decorHeight / 6) imePx = diff;
    }
    if (imePx > 0 && decorHeight > 0 && surfaceHeightPx > 0) {
        return static_cast<int>(std::lround(double(imePx) * double(surfaceHeightPx) / double(decorHeight)));
    }
    return imePx;
#else
    (void)surfaceHeightPx;
    return 0;
#endif
}

} // namespace playback::platform::android
