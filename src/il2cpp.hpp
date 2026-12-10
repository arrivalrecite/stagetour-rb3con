#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>

struct Il2CppDomain;
struct Il2CppAssembly;
struct Il2CppImage;
struct Il2CppClass;
struct FieldInfo;
struct Il2CppObject {
    Il2CppClass* klass;
    void* monitor;
};
struct Il2CppString {
    Il2CppObject obj;
    int32_t length;
    wchar_t chars[1];
};
struct Il2CppArray {
    Il2CppObject obj;
    void* bounds;
    uintptr_t max_length;
};
struct MethodInfo {
    void* methodPointer;
};

namespace Il2Cpp {

inline Il2CppDomain* (*domain_get)() = nullptr;
inline const Il2CppAssembly* (*domain_assembly_open)(Il2CppDomain*, const char*) = nullptr;
inline const Il2CppImage* (*assembly_get_image)(const Il2CppAssembly*) = nullptr;
inline Il2CppClass* (*class_from_name)(const Il2CppImage*, const char*, const char*) = nullptr;
inline const MethodInfo* (*class_get_method_from_name)(Il2CppClass*, const char*, int) = nullptr;
inline FieldInfo* (*class_get_field_from_name)(Il2CppClass*, const char*) = nullptr;
inline size_t (*field_get_offset)(FieldInfo*) = nullptr;
inline Il2CppObject* (*object_new)(Il2CppClass*) = nullptr;
inline Il2CppArray* (*array_new)(Il2CppClass*, uintptr_t) = nullptr;
inline Il2CppString* (*string_new)(const char*) = nullptr;
inline Il2CppString* (*string_new_len)(const char*, uint32_t) = nullptr;
inline uint32_t (*gchandle_new)(Il2CppObject*, bool) = nullptr;
inline Il2CppClass* (*class_from_type)(const void*) = nullptr;
inline void* (*class_get_nested_types)(Il2CppClass*, void**) = nullptr;
inline const char* (*class_get_name)(Il2CppClass*) = nullptr;
inline const MethodInfo* (*class_get_methods)(Il2CppClass*, void**) = nullptr;
inline const char* (*method_get_name)(const MethodInfo*) = nullptr;
inline uint32_t (*method_get_param_count)(const MethodInfo*) = nullptr;
inline const char* (*method_get_param_name)(const MethodInfo*, uint32_t) = nullptr;

inline bool Init(HMODULE hGA) {
#define LOAD(n) n = (decltype(n))GetProcAddress(hGA, "il2cpp_" #n); if (!n) return false;
    LOAD(domain_get)
    LOAD(domain_assembly_open)
    LOAD(assembly_get_image)
    LOAD(class_from_name)
    LOAD(class_get_method_from_name)
    LOAD(class_get_field_from_name)
    LOAD(field_get_offset)
    LOAD(object_new)
    LOAD(array_new)
    LOAD(string_new)
    LOAD(string_new_len)
    LOAD(gchandle_new)
    LOAD(class_get_nested_types)
    LOAD(class_get_name)
    LOAD(class_get_methods)
    LOAD(method_get_name)
    LOAD(method_get_param_count)
    LOAD(method_get_param_name)
#undef LOAD
    return true;
}

inline const Il2CppImage* GetImage(const char* assemblyName) {
    auto* dom = domain_get();
    if (!dom) return nullptr;
    auto* asm_ = domain_assembly_open(dom, assemblyName);
    if (!asm_) return nullptr;
    return assembly_get_image(asm_);
}

inline Il2CppClass* FindClass(const char* assemblyName, const char* ns, const char* name) {
    auto* img = GetImage(assemblyName);
    if (!img) return nullptr;
    return class_from_name(img, ns, name);
}

inline void* GetMethodPtr(Il2CppClass* cls, const char* name, int argCount) {
    if (!cls) return nullptr;
    auto* mi = class_get_method_from_name(cls, name, argCount);
    if (!mi) return nullptr;
    return mi->methodPointer;
}

inline void* GetMethodPtrByParamName(Il2CppClass* cls, const char* name, uint32_t argCount, uint32_t paramIdx, const char* paramName) {
    if (!cls || !class_get_methods || !method_get_name || !method_get_param_count || !method_get_param_name) return nullptr;
    void* iter = nullptr;
    while (const MethodInfo* mi = class_get_methods(cls, &iter)) {
        const char* mn = method_get_name(mi);
        if (!mn || strcmp(mn, name) != 0) continue;
        if (method_get_param_count(mi) != argCount) continue;
        const char* pn = method_get_param_name(mi, paramIdx);
        if (pn && strcmp(pn, paramName) == 0) return mi->methodPointer;
    }
    return nullptr;
}

inline size_t GetFieldOffset(Il2CppClass* cls, const char* name) {
    if (!cls) return 0;
    auto* f = class_get_field_from_name(cls, name);
    if (!f) return 0;
    return field_get_offset(f);
}

inline std::string ToUtf8(Il2CppString* s) {
    if (!s || s->length <= 0) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, s->chars, s->length, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(needed, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s->chars, s->length, out.data(), needed, nullptr, nullptr);
    return out;
}

inline uint8_t* ArrayData(Il2CppArray* arr) {
    return (uint8_t*)arr + 0x20;
}

}
