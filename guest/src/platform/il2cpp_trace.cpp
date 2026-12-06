/*
 * il2cpp init/lookup trampolines (port of the parts of the adapter's pthread_abi.cpp
 * that are not about pthreads).
 *
 * The engine reaches libil2cpp through function pointers it resolves itself; the
 * slot filler in jni_emu_port.cpp replaces a few of those slots with these wrappers
 * so the runtime initialisation result and the first failed class lookups are
 * visible.  On HarmonyOS the same file also redirected bionic pthread entry points;
 * on this port the guest *is* bionic, so only the tracing wrappers remain.
 */
#include <cstdio>

#include <hilog/log.h>

#undef LOG_DOMAIN
#undef LOG_TAG
#define LOG_DOMAIN 0x0000
#define LOG_TAG "TransIl2cpp"

#define LOGI(fmt, ...) OH_LOG_Print(LOG_APP, LOG_INFO, LOG_DOMAIN, LOG_TAG, fmt, ##__VA_ARGS__)

namespace {

int (*g_realIl2cppInit)(const char *) = nullptr;
void *(*g_realIl2cppDomainGet)() = nullptr;
void *(*g_realClassFromName)(void *, const char *, const char *) = nullptr;
void *(*g_realClassGetMethod)(void *, const char *, int) = nullptr;

}  // namespace

extern "C" void ReaSetRealIl2cppInit(void *init, void *domainGet) {
  g_realIl2cppInit = reinterpret_cast<int (*)(const char *)>(init);
  g_realIl2cppDomainGet = reinterpret_cast<void *(*)()>(domainGet);
}

extern "C" int rea_il2cpp_init(const char *domainName) {
  const int result = g_realIl2cppInit ? g_realIl2cppInit(domainName) : -1;
  LOGI("il2cpp_init(\"%{public}s\") = %{public}d", domainName ? domainName : "(null)", result);
  return result;
}

extern "C" void *rea_il2cpp_domain_get() {
  void *domain = g_realIl2cppDomainGet ? g_realIl2cppDomainGet() : nullptr;
  LOGI("il2cpp_domain_get() = %{public}p", domain);
  return domain;
}

extern "C" void ReaSetRealIl2cppLookups(void *classFromName, void *classGetMethod) {
  g_realClassFromName = reinterpret_cast<void *(*)(void *, const char *, const char *)>(classFromName);
  g_realClassGetMethod = reinterpret_cast<void *(*)(void *, const char *, int)>(classGetMethod);
}

extern "C" void *rea_il2cpp_class_from_name(void *image, const char *nameSpace, const char *name) {
  void *klass = g_realClassFromName ? g_realClassFromName(image, nameSpace, name) : nullptr;
  static int reported = 0;
  if (!klass && reported < 400) {
    LOGI("il2cpp_class_from_name(image=%{public}p %{public}s::%{public}s) = null", image,
         nameSpace ? nameSpace : "", name ? name : "");
    ++reported;
  }
  return klass;
}

extern "C" void *rea_il2cpp_class_get_method_from_name(void *klass, const char *name, int argc) {
  void *method = g_realClassGetMethod ? g_realClassGetMethod(klass, name, argc) : nullptr;
  static int reported = 0;
  if (!method && reported < 400) {
    LOGI("il2cpp_class_get_method_from_name(klass=%{public}p, %{public}s, %{public}d) = null", klass,
         name ? name : "", argc);
    ++reported;
  }
  return method;
}
