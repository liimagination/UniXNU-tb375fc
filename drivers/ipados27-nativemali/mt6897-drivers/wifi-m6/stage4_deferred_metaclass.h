#pragma once
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
static inline const OSMetaClass *stage4_lookup_metaclass(const char *name) {
    const OSSymbol *sym = OSSymbol::withCStringNoCopy(name);
    const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    if (sym) sym->release();
    return mc;
}
#undef OSDefineMetaClassWithInit
#define OSDefineMetaClassWithInit(className, superclassName, init) \
    className::MetaClass className::gMetaClass; \
    const OSMetaClass * const className::metaClass = &className::gMetaClass; \
    const OSMetaClass * const className::superClass = nullptr; \
    className::className(const OSMetaClass *meta) : superclassName(meta) { } \
    className::~className() { } \
    const OSMetaClass * className::getMetaClass() const { return &gMetaClass; }
#undef OSMetaClassConstructorInit
#define OSMetaClassConstructorInit(className, superclassName, init) \
    className::MetaClass::MetaClass() \
    : OSMetaClass(#className, stage4_lookup_metaclass(#superclassName), sizeof(className)) \
    { init; }
#undef OSMetaClassConstructorInitWithZone
#define OSMetaClassConstructorInitWithZone(className, superclassName, init, zflags) \
    declareZone(className) \
    className::MetaClass::MetaClass() \
    : OSMetaClass(#className, stage4_lookup_metaclass(#superclassName), sizeof(className), &(className##_zone), nullptr, zflags) \
    { init; }
