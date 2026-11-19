#include "GlobalMetadata.h"

#include "il2cpp-api-types.h"
#include "il2cpp-config.h"


#include <map>
#include <limits>
#include <il2cpp-runtime-metadata.h>
#include "il2cpp-class-internals.h"
#include "il2cpp-metadata.h"
#include "il2cpp-tabledefs.h"
#include "il2cpp-runtime-stats.h"
#include "gc/GarbageCollector.h"
#include "metadata/ArrayMetadata.h"
#include "metadata/CustomAttributeDataReader.h"
#include "metadata/CustomAttributeCreator.h"
#include "metadata/GenericMetadata.h"
#include "metadata/GenericMethod.h"
#include "metadata/Il2CppTypeCompare.h"
#include "metadata/Il2CppTypeHash.h"
#include "metadata/Il2CppGenericContextCompare.h"
#include "metadata/Il2CppGenericContextHash.h"
#include "metadata/Il2CppGenericInstCompare.h"
#include "metadata/Il2CppGenericInstHash.h"
#include "metadata/Il2CppGenericMethodCompare.h"
#include "metadata/Il2CppGenericMethodHash.h"
#include "metadata/Il2CppSignature.h"
#include "os/Atomic.h"
#include "os/Mutex.h"
#include "utils/CallOnce.h"
#include "utils/Collections.h"
#include "utils/HashUtils.h"
#include "utils/Il2CppHashMap.h"
#include "utils/Il2CppHashSet.h"
#include "utils/InitOnce.h"
#include "utils/Memory.h"
#include "utils/MemoryRead.h"
#include "utils/StringUtils.h"
#include "utils/PathUtils.h"
#include "vm/Assembly.h"
#include "vm/Class.h"
#include "vm/ClassInlines.h"
#include "vm/GenericClass.h"
#include "vm/MetadataAlloc.h"
#include "vm/MetadataLoader.h"
#include "vm/MetadataLock.h"
#include "vm/Exception.h"
#include "vm/Method.h"
#include "vm/Object.h"
#include "vm/String.h"
#include "vm/Type.h"
#include "vm-utils/MethodDefinitionKey.h"
#include "vm-utils/NativeSymbol.h"
#include "vm-utils/VmStringUtils.h"

#include "Baselib.h"
#include "Cpp/ReentrantLock.h"

#include "GlobalMetadataFileInternals.h"
#include "MetadataDeserialization.h"

#include "hybridclr/interop/HybridClrApi.h"

typedef struct Il2CppImageGlobalMetadata
{
    TypeDefinitionIndex typeStart;
    // Global index of this image's first field/property/event/method. Used to reconstruct the
    // corresponding metadata tokens, which are no longer stored per-member.
    FieldIndex fieldStart;
    PropertyIndex propertyStart;
    EventIndex eventStart;
    MethodIndex methodStart;
    TypeDefinitionIndex exportedTypeStart;
    CustomAttributeIndex customAttributeStart;
    MethodIndex entryPointIndex;
    const Il2CppImage* image;
    uint32_t invokerIndicesStart;
    uint32_t rgctxRangesStart;
    uint32_t rgctxRangesCount;
    uint32_t staticConstructorStart;
    uint32_t staticConstructorCount;
} Il2CppImageGlobalMetadata;

static int32_t s_MetadataImagesCount = 0;
static Il2CppImageGlobalMetadata* s_MetadataImagesTable = NULL;
static SerializedIndexSizes s_SerializedIndexSizes;
static int32_t s_GeneratedMethodsStart = 0;

static TypeDefinitionIndex GetIndexForTypeDefinitionInternal(const Il2CppMetadataTypeHandle typeHandle);
Il2CppTypeDefinition Public_GetTypeDefinitionFromTypeHandle(Il2CppMetadataTypeHandle handle);
Il2CppMethodDefinition Public_GetMethodDefinitionFromHandle(Il2CppMetadataMethodDefinitionHandle handle);
MethodIndex Public_GetMethodIndexFromMethodHandle(Il2CppMetadataMethodDefinitionHandle handle);
static uint16_t GetParameterCount(Il2CppMethodDefinition methodDefinition);
static TypeIndex GetReturnTypeIndex(const Il2CppMethodDefinition& methodDefinition);
static Il2CppClass* GetTypeInfoFromTypeDefinitionIndex(TypeDefinitionIndex index);
static Il2CppClass* FromTypeDefinition(TypeDefinitionIndex index);
static GenericParameterIndex GetIndexForGenericParameter(Il2CppMetadataGenericParameterHandle handle);
static Il2CppMetadataGenericParameterHandle GetGenericParameterFromIndexInternal(GenericParameterIndex index);
static Il2CppMetadataGenericContainerHandle GetGenericContainerFromIndex(GenericContainerIndex index);
static Il2CppMetadataTypeHandle GetTypeHandle(TypeDefinitionIndex index);
static const Il2CppImageGlobalMetadata* GetImageMetadataForTypeDefinitionIndex(TypeDefinitionIndex index);
static const Il2CppImage* GetImageForTypeDefinitionIndex(TypeDefinitionIndex index);

static void* s_GlobalMetadata;
static void* s_GlobalMetadataEnd;
static const Il2CppGlobalMetadataHeader* s_GlobalMetadataHeader;

static const MethodInfo** s_MethodInfoDefinitionTable = NULL;

static Il2CppString** s_StringLiteralTable = NULL;

static il2cpp::utils::OnceFlag s_CustomAttributesOnceFlag;
static int s_CustomAttributesCount;

static const Il2CppCodeRegistration * s_GlobalMetadata_CodeRegistration;
static const Il2CppMetadataRegistration * s_Il2CppMetadataRegistration;

static Il2CppClass** s_TypeInfoTable = NULL;
static Il2CppClass** s_TypeInfoDefinitionTable = NULL;

static const int kBitIsValueType = 1;
static const int kBitIsEnum = 2;
static const int kBitHasFinalizer = 3;
static const int kBitHasStaticConstructor = 4;
static const int kBitIsBlittable = 5;
static const int kBitIsImportOrWindowsRuntime = 6;
static const int kPackingSize = 7;     // This uses 4 bits from bit 7 to bit 10
static const int kPackingSizeIsDefault = 11;
static const int kClassSizeIsDefault = 12;
static const int kSpecifiedPackingSize = 13; // This uses 4 bits from bit 13 to bit 16
static const int kBitIsByRefLike = 17;
static const int kBitHasInlineArray = 18;
static const int kBitHasIDynamicInterfaceCastable = 19;
static const int kBitHasGeneratedMethods = 20;

template<typename T>
static T MetadataOffset(const void* metadata, size_t sectionOffset, size_t itemIndex)
{
    return reinterpret_cast<T>(reinterpret_cast<uint8_t*>(const_cast<void*>(metadata)) + sectionOffset) + itemIndex;
}

bool Public_IsAOTMetadata(const void* data)
{
    return (size_t)s_GlobalMetadata <= (size_t)data && (size_t)data < (size_t)s_GlobalMetadataEnd;
}

static const char* GetStringFromIndex(StringIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetCStringFromIndex(index);
    }
    IL2CPP_ASSERT(index <= s_GlobalMetadataHeader->strings.size);
    return MetadataOffset<const char*>(s_GlobalMetadata, s_GlobalMetadataHeader->strings.offset, index);
}

const char* Public_GetStringFromIndex(StringIndex index)
{
    return GetStringFromIndex(index);
}

static const char* GetWindowsRuntimeStringFromIndex(StringIndex index)
{
    IL2CPP_ASSERT(index <= s_GlobalMetadataHeader->windowsRuntimeStrings.size);
    return MetadataOffset<const char*>(s_GlobalMetadata, s_GlobalMetadataHeader->windowsRuntimeStrings.offset, index);
}

// Returns the side-table entry for a type with generated methods, or nullptr if not found.
static int CompareGeneratedMethodTypeInfoByTypeIndex(const void* pkey, const void* pelem)
{
    const TypeDefinitionIndex key = *static_cast<const TypeDefinitionIndex*>(pkey);
    const TypeDefinitionIndex elem = static_cast<const Il2CppGeneratedMethodTypeInfo*>(pelem)->typeIndex;
    return key<elem ? -1 : key> elem ? 1 : 0;
}

static const Il2CppGeneratedMethodTypeInfo* FindGeneratedMethodTypeInfo(TypeDefinitionIndex typeIndex)
{
    const int32_t count = s_GlobalMetadataHeader->generatedMethodTypeInfos.count;
    if (count == 0)
        return nullptr;
    const auto* infos = MetadataOffset<const Il2CppGeneratedMethodTypeInfo*>(s_GlobalMetadata, s_GlobalMetadataHeader->generatedMethodTypeInfos.offset, 0);
    return static_cast<const Il2CppGeneratedMethodTypeInfo*>(bsearch(&typeIndex, infos, count, sizeof(Il2CppGeneratedMethodTypeInfo), CompareGeneratedMethodTypeInfoByTypeIndex));
}

// Maps a type-local method index (0..method_count-1) to a global metadata index.
// Types with generated methods have two disjoint ranges: originals at methodStart and generateds at generatedMethodStart.
static MethodIndex MethodMetadataIndexFromTypeDefinitionIndex(const Il2CppTypeDefinition& typeDefinition, TypeDefinitionIndex typeIndex, int32_t typeDefIndex)
{
    if (!((typeDefinition.bitfield >> (kBitHasGeneratedMethods - 1)) & 1))
        return typeDefinition.methodStart + typeDefIndex;

    const Il2CppGeneratedMethodTypeInfo* info = FindGeneratedMethodTypeInfo(typeIndex);
    IL2CPP_ASSERT(info != nullptr);

    const int32_t generatedMethodCount = static_cast<int32_t>(info->generatedMethodCount);
    const int32_t nonGeneratedMethodCount = typeDefinition.method_count - generatedMethodCount;

    if (typeDefIndex < nonGeneratedMethodCount)
        return typeDefinition.methodStart + typeDefIndex;

    const int32_t generatedOffset = typeDefIndex - nonGeneratedMethodCount;
    IL2CPP_ASSERT(generatedOffset < generatedMethodCount);
    return info->generatedMethodStart + generatedOffset;
}

// Maps a global metadata method index to a type-local method index (0..method_count-1).
static int32_t MethodTypeDefinitionIndexFromMetadataIndex(const Il2CppTypeDefinition& typeDefinition, TypeDefinitionIndex typeIndex, MethodIndex methodIndex)
{
    if (!((typeDefinition.bitfield >> (kBitHasGeneratedMethods - 1)) & 1))
        return methodIndex - typeDefinition.methodStart;

    const Il2CppGeneratedMethodTypeInfo* info = FindGeneratedMethodTypeInfo(typeIndex);
    IL2CPP_ASSERT(info != nullptr);
    const int32_t generatedMethodCount = static_cast<int32_t>(info->generatedMethodCount);
    const int32_t nonGeneratedMethodCount = typeDefinition.method_count - generatedMethodCount;

    if (methodIndex < typeDefinition.methodStart + nonGeneratedMethodCount)
        return methodIndex - typeDefinition.methodStart;

    return nonGeneratedMethodCount + static_cast<int32_t>(methodIndex - info->generatedMethodStart);
}

static uint32_t GetMethodToken(const Il2CppImageGlobalMetadata* imageMetadata, const Il2CppTypeDefinition& typeDefinition, TypeDefinitionIndex typeIndex, MethodIndex methodIndex)
{
    const Il2CppGeneratedMethodTypeInfo* genInfo = ((typeDefinition.bitfield >> (kBitHasGeneratedMethods - 1)) & 1) ? FindGeneratedMethodTypeInfo(typeIndex) : nullptr;
    if (genInfo != nullptr && methodIndex >= genInfo->generatedMethodStart)
    {
        const auto* tokens = MetadataOffset<const uint32_t*>(s_GlobalMetadata, s_GlobalMetadataHeader->generatedMethodTokens.offset, 0);
        return tokens[methodIndex - s_GeneratedMethodsStart];
    }
    return IL2CPP_TOKEN_METHOD_DEF | (methodIndex - imageMetadata->methodStart + 1);
}

static const Il2CppMetadataMethodDefinitionHandle GetMethodDefinitionFromIndex(MethodIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetMethodDefinitionHandleFromIndex(index);
    }
    const auto numMethods = s_GlobalMetadataHeader->methods.count;
    const auto serializedSize = s_GlobalMetadataHeader->methods.size / numMethods;
    IL2CPP_ASSERT(index >= 0 && index < numMethods);
    const auto* methods = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methods.offset;
    const auto* method = methods + index * serializedSize;
    return reinterpret_cast<Il2CppMetadataMethodDefinitionHandle>(method);
}

Il2CppMetadataMethodDefinitionHandle Public_GetMethodDefinitionHandleFromIndex(MethodIndex index)
{
    return GetMethodDefinitionFromIndex(index);
}

Il2CppMethodDefinition Public_GetMethodDefinitionFromIndex(MethodIndex index)
{
    return Public_GetMethodDefinitionFromHandle(GetMethodDefinitionFromIndex(index));
}

Il2CppMethodDefinition Public_GetMethodDefinitionFromHandle(Il2CppMetadataMethodDefinitionHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(handle))
    {
        return *(const Il2CppMethodDefinition*)(handle);
    }
    Il2CppMethodDefinition method = DeserializeMethodDefinition(handle, s_SerializedIndexSizes);
    const auto type = DeserializeTypeDefinition(GetTypeHandle(method.declaringType), s_SerializedIndexSizes);
    method.token = GetMethodToken(GetImageMetadataForTypeDefinitionIndex(method.declaringType), type,
        method.declaringType, Public_GetMethodIndexFromMethodHandle(handle));
    method.returnType = GetReturnTypeIndex(method);
    method.parameterCount = GetParameterCount(method);
    method.returnParameterToken = il2cpp::vm::GlobalMetadata::GetReturnParameterToken(handle);
    return method;
}


const MethodInfo* il2cpp::vm::GlobalMetadata::GetMethodInfoFromMethodDefinitionIndex(MethodIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetMethodInfoFromMethodDefinitionIndex(index);
    }
    IL2CPP_ASSERT(index >= 0 && index < s_GlobalMetadataHeader->methods.count);

    return utils::InitOnce(&s_MethodInfoDefinitionTable[index], &g_MetadataLock, [index](il2cpp::os::FastAutoLock& _)
    {
        const Il2CppMetadataMethodDefinitionHandle handle = GetMethodDefinitionFromIndex(index);
        const Il2CppMethodDefinition methodDefinition = DeserializeMethodDefinition(handle, s_SerializedIndexSizes);
        Il2CppClass* typeInfo = GetTypeInfoFromTypeDefinitionIndex(methodDefinition.declaringType);
        const MethodInfo** methods = il2cpp::vm::Class::GetMethods(typeInfo);
        const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(typeInfo->typeMetadataHandle, s_SerializedIndexSizes);
        const int32_t methodIndex = MethodTypeDefinitionIndexFromMetadataIndex(typeDefinition, methodDefinition.declaringType, index);
        return methods[methodIndex];
    });
}

static const Il2CppEventDefinition GetEventDefinitionFromIndex(EventIndex index)
{
    const auto numEvents = s_GlobalMetadataHeader->events.count;
    const auto serializedSize = s_GlobalMetadataHeader->events.size / numEvents;
    IL2CPP_ASSERT(index >= 0 && index < numEvents);
    const auto* events = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->events.offset;
    return DeserializeEventDefinition(events + index * serializedSize, s_SerializedIndexSizes);
}

static Il2CppPropertyDefinition GetPropertyDefinitionFromIndex(PropertyIndex index)
{
    const auto numProperties = s_GlobalMetadataHeader->properties.count;
    const auto serializedSize = s_GlobalMetadataHeader->properties.size / numProperties;
    IL2CPP_ASSERT(index >= 0 && index < numProperties);
    const auto* properties = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->properties.offset;
    return DeserializePropertyDefinition(properties + index * serializedSize, s_SerializedIndexSizes);
}

static const Il2CppParameterDefinition GetParameterDefinitionFromIndex(const Il2CppImage* image, const ParameterIndex index)
{
    if (image && hybridclr::interop::HybridClrApi::IsInterpreterImage(image))
    {
        return *hybridclr::interop::HybridClrApi::GetParameterDefinitionFromIndex(image, index);
    }
    const auto numParameters = s_GlobalMetadataHeader->parameters.count;
    const auto parameterSize = s_GlobalMetadataHeader->parameters.size / numParameters;
    IL2CPP_ASSERT(index >= 0 && index < numParameters);
    const auto* parameters = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->parameters.offset;
    return DeserializeParameterDefinition(parameters + index * parameterSize, s_SerializedIndexSizes);
}

Il2CppParameterDefinition Public_GetParameterDefinitionFromIndex(const Il2CppImage* image, const ParameterIndex index)
{
    return GetParameterDefinitionFromIndex(image, index);
}

static Il2CppGenericMethod BuildGenericMethodFromIndex(GenericMethodIndex index)
{
    Il2CppGenericMethodKey key = il2cpp::vm::GlobalMetadata::BuildGenericMethodFromMethodSpec(index);

    Il2CppGenericMethod gmethod = { 0 };
    gmethod.methodDefinition = il2cpp::vm::GlobalMetadata::GetMethodInfoFromMethodHandle(key.methodDefinitionHandle);
    gmethod.context = key.context;
    return gmethod;
}

// Resolve a generic method index back to its definition and generic instances. The method specs are
// split across three category tables; their indices form three contiguous ranges in this
// order: methodSpecsOnGenericType, then genericMethodSpecsOnType, then methodSpecs.
Il2CppGenericMethodKey il2cpp::vm::GlobalMetadata::BuildGenericMethodFromMethodSpec(GenericMethodIndex index)
{
    IL2CPP_ASSERT(index >= 0);
    const int32_t onGenericTypeCount = s_GlobalMetadataHeader->methodSpecsOnGenericType.count;
    const int32_t genericOnTypeCount = s_GlobalMetadataHeader->genericMethodSpecsOnType.count;

    MethodIndex methodDefinitionIndex;
    GenericInstIndex classIndexIndex = -1;
    GenericInstIndex methodIndexIndex = -1;

    if (index < onGenericTypeCount)
    {
        const auto stride = s_GlobalMetadataHeader->methodSpecsOnGenericType.size / onGenericTypeCount;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methodSpecsOnGenericType.offset;
        const Il2CppMethodSpecOnGenericType methodSpec = DeserializeMethodSpecOnGenericType(base + index * stride, s_SerializedIndexSizes);
        methodDefinitionIndex = methodSpec.methodDefinitionIndex;
        classIndexIndex = methodSpec.classIndexIndex;
    }
    else if (index < onGenericTypeCount + genericOnTypeCount)
    {
        const auto localIndex = index - onGenericTypeCount;
        const auto stride = s_GlobalMetadataHeader->genericMethodSpecsOnType.size / genericOnTypeCount;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->genericMethodSpecsOnType.offset;
        const Il2CppGenericMethodSpecOnType methodSpec = DeserializeGenericMethodSpecOnType(base + localIndex * stride, s_SerializedIndexSizes);
        methodDefinitionIndex = methodSpec.methodDefinitionIndex;
        methodIndexIndex = methodSpec.methodIndexIndex;
    }
    else
    {
        const auto localIndex = index - onGenericTypeCount - genericOnTypeCount;
        IL2CPP_ASSERT(localIndex < s_GlobalMetadataHeader->methodSpecs.count);
        const auto stride = s_GlobalMetadataHeader->methodSpecs.size / s_GlobalMetadataHeader->methodSpecs.count;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methodSpecs.offset;
        const Il2CppMethodSpec methodSpec = DeserializeMethodSpec(base + localIndex * stride, s_SerializedIndexSizes);
        methodDefinitionIndex = methodSpec.methodDefinitionIndex;
        classIndexIndex = methodSpec.classIndexIndex;
        methodIndexIndex = methodSpec.methodIndexIndex;
    }

    const Il2CppMetadataMethodDefinitionHandle handle = GetMethodDefinitionFromIndex(methodDefinitionIndex);
    const Il2CppGenericInst* classInst = NULL;
    const Il2CppGenericInst* methodInst = NULL;
    if (classIndexIndex != -1)
    {
        IL2CPP_ASSERT(classIndexIndex < s_Il2CppMetadataRegistration->genericInstsCount);
        classInst = s_Il2CppMetadataRegistration->genericInsts[classIndexIndex];
    }
    if (methodIndexIndex != -1)
    {
        IL2CPP_ASSERT(methodIndexIndex < s_Il2CppMetadataRegistration->genericInstsCount);
        methodInst = s_Il2CppMetadataRegistration->genericInsts[methodIndexIndex];
    }

    Il2CppGenericMethodKey key = { 0 };
    key.methodDefinitionHandle = handle;
    key.context.class_inst = classInst;
    key.context.method_inst = methodInst;
    return key;
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetMethodInfoFromEncodedIndex(EncodedMethodIndex methodIndex, Il2CppRGCTXInitMode rgctxInitMode)
{
    Il2CppMetadataUsage usage = GetEncodedIndexType(methodIndex);

    uint32_t index = GetDecodedMethodIndex(methodIndex);

    switch (GetEncodedIndexType(methodIndex))
    {
        case kIl2CppMetadataUsageMethodRef:
            return il2cpp::metadata::GenericMethod::GetMethod(BuildGenericMethodFromIndex(index), rgctxInitMode);
        case kIl2CppMetadataUsageMethodDef:
            return il2cpp::vm::GlobalMetadata::GetMethodInfoFromMethodDefinitionIndex(index);
        case kIl2CppMetadataUsageInvalid:
        {
            switch (index)
            {
                case kIl2CppInvalidMetadataUsageNoData:
                    return NULL;
                case kIl2CppInvalidMetadataUsageAmbiguousMethod:
                    return il2cpp::vm::Method::GetAmbiguousMethodInfo();
                case kIl2CppInvalidMetadataUsageAmbiguousStaticMethod:
                    return il2cpp::vm::Method::GetStaticAmbiguousMethodInfo();
                case kIl2CppInvalidMetadataUsageEntryPointNotFound:
                    return il2cpp::vm::Method::GetEntryPointNotFoundMethodInfo();
                case kIl2CppInvalidMetadataUsageStaticEntryPointNotFound:
                    return il2cpp::vm::Method::GetStaticEntryPointNotFoundMethodInfo();
                default:
                    IL2CPP_ASSERT(0);
                    break;
            }
        }
        default:
            IL2CPP_ASSERT(0);
            break;
    }

    return NULL;
}

static Il2CppString* GetStringLiteralFromIndex(StringLiteralIndex index)
{
    if (index == kStringLiteralIndexInvalid)
        return NULL;

    IL2CPP_ASSERT(
        index >= 0
        && index + 1 < s_GlobalMetadataHeader->stringLiterals.size / static_cast<int32_t>(sizeof(Il2CppStringLiteral))
        && "Invalid string literal index "
    );

    if (s_StringLiteralTable[index])
        return s_StringLiteralTable[index];

    const Il2CppStringLiteral* stringLiteral = (const Il2CppStringLiteral*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->stringLiterals.offset) + index;
    const Il2CppStringLiteral* nextLiteral = stringLiteral + 1;
    const auto* startOfDataTable = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->stringLiteralData.offset;
    const auto* startOfStringData = startOfDataTable + stringLiteral->dataIndex;
    const auto* startOfNextString = startOfDataTable + nextLiteral->dataIndex;
    const auto stringLength = static_cast<uint32_t>(startOfNextString - startOfStringData);
    Il2CppString* newString = il2cpp::vm::String::NewLen(startOfStringData, stringLength);
    Il2CppString* prevString = il2cpp::os::Atomic::CompareExchangePointer<Il2CppString>(s_StringLiteralTable + index, newString, NULL);
    if (prevString == NULL)
    {
        il2cpp::gc::GarbageCollector::SetWriteBarrier((void**)s_StringLiteralTable + index);
        return newString;
    }
    return prevString;
}

static FieldInfo* GetFieldInfoFromIndex(EncodedMethodIndex index)
{
    const auto numFieldRefs = s_GlobalMetadataHeader->fieldRefs.count;
    IL2CPP_ASSERT(s_GlobalMetadataHeader->fieldRefs.size >= 0 && index < static_cast<uint32_t>(numFieldRefs));

    const auto fieldRefSize = s_GlobalMetadataHeader->fieldRefs.size / numFieldRefs;
    const auto* fieldRefs = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->fieldRefs.offset;
    const auto fieldRef = DeserializeFieldRef(fieldRefs + index * fieldRefSize, s_SerializedIndexSizes);
    const Il2CppClass* typeInfo = il2cpp::vm::GlobalMetadata::GetTypeInfoFromTypeIndex(fieldRef.typeIndex);
    return typeInfo->fields + fieldRef.fieldIndex;
}

void il2cpp::vm::GlobalMetadata::Register(const Il2CppCodeRegistration* const codeRegistration, const Il2CppMetadataRegistration* const metadataRegistration, const Il2CppCodeGenOptions* const codeGenOptions)
{
    s_GlobalMetadata_CodeRegistration = codeRegistration;
    s_Il2CppMetadataRegistration = metadataRegistration;
}

typedef void (*Il2CppTypeUpdater)(Il2CppType*);

static void InitializeTypeHandle(Il2CppType* type)
{
    type->data.typeHandle = il2cpp::vm::GlobalMetadata::GetTypeHandleFromIndex(type->data.__klassIndex);
}

static void ClearTypeHandle(Il2CppType* type)
{
    type->data.__klassIndex = GetIndexForTypeDefinitionInternal(type->data.typeHandle);
}

static void InitializeGenericParameterHandle(Il2CppType* type)
{
    type->data.genericParameterHandle = GetGenericParameterFromIndexInternal(type->data.__genericParameterIndex);
}

static void ClearGenericParameterHandle(Il2CppType* type)
{
    type->data.__genericParameterIndex = GetIndexForGenericParameter(reinterpret_cast<Il2CppMetadataGenericParameterHandle>(type->data.genericParameterHandle));
}

static void ProcessIl2CppTypeDefinitions(Il2CppTypeUpdater updateTypeDef, Il2CppTypeUpdater updateGenericParam)
{
    for (int32_t i = 0; i < s_Il2CppMetadataRegistration->typesCount; i++)
    {
        const Il2CppType* type = s_Il2CppMetadataRegistration->types[i];
        switch (type->type)
        {
            case IL2CPP_TYPE_VOID:
            case IL2CPP_TYPE_BOOLEAN:
            case IL2CPP_TYPE_CHAR:
            case IL2CPP_TYPE_I1:
            case IL2CPP_TYPE_U1:
            case IL2CPP_TYPE_I2:
            case IL2CPP_TYPE_U2:
            case IL2CPP_TYPE_I4:
            case IL2CPP_TYPE_U4:
            case IL2CPP_TYPE_I8:
            case IL2CPP_TYPE_U8:
            case IL2CPP_TYPE_R4:
            case IL2CPP_TYPE_R8:
            case IL2CPP_TYPE_STRING:
            case IL2CPP_TYPE_VALUETYPE:
            case IL2CPP_TYPE_CLASS:
            case IL2CPP_TYPE_I:
            case IL2CPP_TYPE_U:
            case IL2CPP_TYPE_OBJECT:
            case IL2CPP_TYPE_TYPEDBYREF:
                // The Il2Cpp conversion process writes these types in a writeable section
                // So we can const_cast them here safely
                updateTypeDef(const_cast<Il2CppType*>(type));
                break;
            case IL2CPP_TYPE_VAR:
            case IL2CPP_TYPE_MVAR:
                updateGenericParam(const_cast<Il2CppType*>(type));
                break;
            default:
                // Nothing do to
                break;
        }
    }
}

bool il2cpp::vm::GlobalMetadata::Initialize(int32_t* imagesCount, int32_t* assembliesCount)
{
    s_GlobalMetadata = vm::MetadataLoader::LoadMetadataFile("global-metadata.dat");
    if (!s_GlobalMetadata)
        return false;

    s_GlobalMetadataHeader = (const Il2CppGlobalMetadataHeader*)s_GlobalMetadata;
    IL2CPP_ASSERT(s_GlobalMetadataHeader->sanity == 0xFAB11BAF);
    IL2CPP_ASSERT(s_GlobalMetadataHeader->version == 112);
    IL2CPP_ASSERT(s_GlobalMetadataHeader->stringLiterals.offset == sizeof(Il2CppGlobalMetadataHeader));
    
    const Il2CppSectionMetadata& lastSection = s_GlobalMetadataHeader->generatedMethodTokens;
    s_GlobalMetadataEnd = static_cast<char*>(s_GlobalMetadata) + lastSection.offset + lastSection.size;

    s_MetadataImagesCount = *imagesCount = s_GlobalMetadataHeader->images.count;
    *assembliesCount = s_GlobalMetadataHeader->assemblies.count;

    s_SerializedIndexSizes = SerializedIndexSizes {
        GetIndexSize(s_Il2CppMetadataRegistration->typesCount),
        GetIndexSize(s_GlobalMetadataHeader->genericParameters.count),
        GetIndexSize(s_GlobalMetadataHeader->genericContainers.count),
        GetIndexSize(s_GlobalMetadataHeader->typeDefinitions.count),
        GetIndexSize(s_GlobalMetadataHeader->parameters.count),
        GetIndexSize(s_GlobalMetadataHeader->interfaceOffsets.count),
        GetIndexSize(s_GlobalMetadataHeader->events.count),
        GetIndexSize(s_GlobalMetadataHeader->properties.count),
        GetIndexSize(s_GlobalMetadataHeader->nestedTypes.count),
        GetIndexSize(s_GlobalMetadataHeader->fields.count),
        GetIndexSize(s_GlobalMetadataHeader->fieldAndParameterDefaultValueData.count),
        GetIndexSize(s_GlobalMetadataHeader->methods.count),
        GetIndexSize(s_Il2CppMetadataRegistration->genericInstsCount),
        GetIndexSize(s_GlobalMetadataHeader->methodSpecsOnGenericType.count + s_GlobalMetadataHeader->genericMethodSpecsOnType.count + s_GlobalMetadataHeader->methodSpecs.count),
        GetIndexSize(s_GlobalMetadata_CodeRegistration->genericMethodPointersCount),
        GetIndexSize(s_GlobalMetadata_CodeRegistration->invokerPointersCount),
        GetIndexSize(s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.count),
    };

    // Pre-allocate these arrays so we don't need to lock when reading later.
    // These arrays hold the runtime metadata representation for metadata explicitly
    // referenced during conversion. There is a corresponding table of same size
    // in the converted metadata, giving a description of runtime metadata to construct.
    s_MetadataImagesTable = (Il2CppImageGlobalMetadata*)IL2CPP_CALLOC(s_MetadataImagesCount, sizeof(Il2CppImageGlobalMetadata));
    s_TypeInfoTable = (Il2CppClass**)IL2CPP_CALLOC(s_Il2CppMetadataRegistration->typesCount, sizeof(Il2CppClass*));
    s_TypeInfoDefinitionTable = (Il2CppClass**)IL2CPP_CALLOC(s_GlobalMetadataHeader->typeDefinitions.count, sizeof(Il2CppClass*));
    s_MethodInfoDefinitionTable = (const MethodInfo**)IL2CPP_CALLOC(s_GlobalMetadataHeader->methods.count, sizeof(MethodInfo*));


    // All generated methods are appended after all original methods in the global table.
    // s_GeneratedMethodsStart is the index of the first generated method; tokens are indexed
    // as generatedMethodTokens[methodIndex - s_GeneratedMethodsStart].
    s_GeneratedMethodsStart = s_GlobalMetadataHeader->methods.count - s_GlobalMetadataHeader->generatedMethodTokens.count;

    ProcessIl2CppTypeDefinitions(InitializeTypeHandle, InitializeGenericParameterHandle);

    return true;
}

void il2cpp::vm::GlobalMetadata::InitializeAllMethodMetadata()
{
    for (size_t i = 0; i < s_Il2CppMetadataRegistration->metadataUsagesCount; i++)
    {
        uintptr_t* metadataPointer = reinterpret_cast<uintptr_t*>(s_Il2CppMetadataRegistration->metadataUsages[i]);
        Il2CppMetadataUsage usage = GetEncodedIndexType(static_cast<uint32_t>(*metadataPointer));
        switch (usage)
        {
            case kIl2CppMetadataUsageTypeInfo:
            case kIl2CppMetadataUsageMethodDef:
            case kIl2CppMetadataUsageMethodRef:
                InitializeRuntimeMetadata(metadataPointer, false);
                break;
            default:
                break;
        }
    }
}

// This method can be called from multiple threads, so it does have a data race. However, each
// thread is reading from the same read-only metadata, so each thread will set the same values.
// Therefore, we can safely ignore thread sanitizer issues in this method.
void* il2cpp::vm::GlobalMetadata::InitializeRuntimeMetadata(uintptr_t* metadataPointer, bool throwOnError, bool allowSharedGeneric) IL2CPP_DISABLE_TSAN
{
    // This must be the only read of *metadataPointer
    // This code has no locks and we need to ensure that we only read metadataPointer once
    // so we don't read it once as an encoded token and once as an initialized pointer
    uintptr_t metadataValue = (uintptr_t)os::Atomic::ReadPtrVal((intptr_t*)metadataPointer);

    if (IsRuntimeMetadataInitialized(metadataValue))
        return (void*)metadataValue;

    uint32_t encodedToken = static_cast<uint32_t>(metadataValue);
    Il2CppMetadataUsage usage = GetEncodedIndexType(encodedToken);
    uint32_t decodedIndex = GetDecodedMethodIndex(encodedToken);

    void* initialized = NULL;

    switch (usage)
    {
        case kIl2CppMetadataUsageTypeInfo:
            initialized = (void*)il2cpp::vm::GlobalMetadata::GetTypeInfoFromTypeIndex(decodedIndex, throwOnError);
            if (initialized && !allowSharedGeneric)
                IL2CPP_ASSERT(!Type::IsSharedGenericMetaType(Class::GetType((Il2CppClass*)initialized)));
            break;
        case kIl2CppMetadataUsageMethodDef:
        case kIl2CppMetadataUsageMethodRef:
            initialized = (void*)GetMethodInfoFromEncodedIndex(encodedToken);
            break;
        case kIl2CppMetadataUsageFieldInfo:
            initialized = (void*)GetFieldInfoFromIndex(decodedIndex);
            break;
        case kIl2CppMetadataUsageStringLiteral:
            initialized = (void*)GetStringLiteralFromIndex(decodedIndex);
            break;
        case kIl2CppMetadataUsageFieldRva:
            const Il2CppType* unused;
            initialized = (void*)GetFieldDefaultValue(GetFieldInfoFromIndex(decodedIndex), &unused);
            {
                const size_t MappedFieldDataAlignment = 8; // Should match System.Reflection.Metadata.ManagedPEBuilder.MappedFieldDataAlignment
                IL2CPP_ASSERT(((uintptr_t)initialized % MappedFieldDataAlignment) == 0);
            }
            break;
        case kIl2CppMetadataUsageInvalid:
            break;
        default:
            IL2CPP_NOT_IMPLEMENTED(il2cpp::vm::GlobalMetadata::InitializeMethodMetadata);
            break;
    }

    if (initialized != NULL)
    {
        IL2CPP_ASSERT(IsRuntimeMetadataInitialized(initialized) && "ERROR: The low bit of the metadata item is still set, alignment issue");
        // Set the metadata pointer last, with a barrier, so it is the last item written
        il2cpp::os::Atomic::PublishPointer((void**)metadataPointer, initialized);
    }

    return initialized;
}

void il2cpp::vm::GlobalMetadata::InitializeStringLiteralTable()
{
    s_StringLiteralTable = (Il2CppString**)il2cpp::gc::GarbageCollector::AllocateFixed(s_GlobalMetadataHeader->stringLiterals.size / sizeof(Il2CppStringLiteral) * sizeof(Il2CppString*), NULL);
}

void il2cpp::vm::GlobalMetadata::InitializeWindowsRuntimeTypeNamesTables(WindowsRuntimeTypeNameToClassMap& windowsRuntimeTypeNameToClassMap, ClassToWindowsRuntimeTypeNameMap& classToWindowsRuntimeTypeNameMap)
{
    const auto typeCount = s_GlobalMetadataHeader->windowsRuntimeTypeNames.count;
    const auto* windowsRuntimeTypeNames = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->windowsRuntimeTypeNames.offset;

    windowsRuntimeTypeNameToClassMap.resize(typeCount / 2 + 1);
    classToWindowsRuntimeTypeNameMap.resize(typeCount);

    for (int32_t i = 0; i < typeCount; i++)
    {
        const auto typeNamePairSize = s_GlobalMetadataHeader->windowsRuntimeTypeNames.size / typeCount;
        const auto* structPtr = windowsRuntimeTypeNames + typeNamePairSize * i;
        Il2CppWindowsRuntimeTypeNamePair typeNamePair = DeserializeWindowsRuntimeTypeNamePair(structPtr, s_SerializedIndexSizes);
        const char* name = GetWindowsRuntimeStringFromIndex(typeNamePair.nameIndex);
        const Il2CppType* type = GetIl2CppTypeFromIndex(typeNamePair.typeIndex);
        Il2CppClass* klass = Class::FromIl2CppType(type);

        if (!Class::IsNullable(klass))
        {
            // Don't add nullable types to name -> klass map because IReference`1<T> and Nullable`1<T>
            // share windows runtime type names, and that would cause a collision.
            windowsRuntimeTypeNameToClassMap.insert(std::make_pair(name, klass));
        }

        classToWindowsRuntimeTypeNameMap.insert(std::make_pair(klass, name));
    }
}

void il2cpp::vm::GlobalMetadata::InitializeUnresolvedSignatureTable(Il2CppUnresolvedSignatureMap& unresolvedSignatureMap)
{
    unresolvedSignatureMap.resize(s_GlobalMetadata_CodeRegistration->unresolvedIndirectCallCount);
    const auto* paramTypes = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->unresolvedIndirectCallParameterTypes.offset;
    const auto typeIndexSize = s_SerializedIndexSizes.typeIndex;

    for (uint32_t i = 0; i < s_GlobalMetadata_CodeRegistration->unresolvedIndirectCallCount; ++i)
    {
        const Il2CppMetadataRange* range = MetadataOffset<Il2CppMetadataRange*>(s_GlobalMetadata, s_GlobalMetadataHeader->unresolvedIndirectCallParameterRanges.offset, i);
        il2cpp::metadata::Il2CppSignature signature;
        signature.Count = range->length;
        signature.Types = (const Il2CppType**)MetadataMalloc(range->length * sizeof(Il2CppType*));

        for (int j = 0; j < range->length; ++j)
        {
            const auto* indexPtr = paramTypes + typeIndexSize * (range->start + j);
            const auto typeIndex = DeserializeIndex<TypeIndex>(indexPtr, typeIndexSize);
            const Il2CppType* type = GetIl2CppTypeFromIndex(typeIndex);
            signature.Types[j] = type;
        }

        unresolvedSignatureMap.insert(std::make_pair(signature, i));
    }
}

void il2cpp::vm::GlobalMetadata::InitializeGenericMethodTable(Il2CppMethodTableMap& methodTableMap)
{
    const int32_t noAdjustorCount = s_GlobalMetadataHeader->genericMethodFunctionsDefinitions.count;
    const int32_t withAdjustorCount = s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.count;
    methodTableMap.resize(noAdjustorCount + withAdjustorCount);

    if (noAdjustorCount > 0)
    {
        const auto stride = s_GlobalMetadataHeader->genericMethodFunctionsDefinitions.size / noAdjustorCount;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->genericMethodFunctionsDefinitions.offset;
        for (int32_t i = 0; i < noAdjustorCount; i++)
        {
            const Il2CppGenericMethodFunctionsDefinitions entry = DeserializeGenericMethodFunctionsDefinitions(base + i * stride, s_SerializedIndexSizes);
            Il2CppGenericMethodIndices indices = { entry.methodIndex, entry.invokerIndex, kMethodIndexInvalid };
            methodTableMap.insert(std::make_pair(metadata::Il2CppMethodSpecOrGenericMethod(entry.genericMethodIndex), indices));
        }
    }

    if (withAdjustorCount > 0)
    {
        const auto stride = s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.size / withAdjustorCount;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.offset;
        for (int32_t i = 0; i < withAdjustorCount; i++)
        {
            const Il2CppGenericMethodFunctionsDefinitionsWithAdjustor entry = DeserializeGenericMethodFunctionsDefinitionsWithAdjustor(base + i * stride, s_SerializedIndexSizes);
            Il2CppGenericMethodIndices indices = { entry.methodIndex, entry.invokerIndex, entry.adjustorThunkIndex };
            methodTableMap.insert(std::make_pair(metadata::Il2CppMethodSpecOrGenericMethod(entry.genericMethodIndex), indices));
        }
    }
}

static void ClearStringLiteralTable()
{
    il2cpp::gc::GarbageCollector::FreeFixed(s_StringLiteralTable);
    s_StringLiteralTable = NULL;
}

static void FreeAndNull(void** pointer)
{
    IL2CPP_FREE(*pointer);
    *pointer = NULL;
}

void il2cpp::vm::GlobalMetadata::Clear()
{
    ClearStringLiteralTable();

    FreeAndNull((void**)&s_MethodInfoDefinitionTable);
    FreeAndNull((void**)&s_TypeInfoTable);
    FreeAndNull((void**)&s_MetadataImagesTable);

    for (int32_t i = 0; i < s_GlobalMetadataHeader->typeDefinitions.count; i++)
    {
        if (s_TypeInfoDefinitionTable[i] != NULL)
            IL2CPP_FREE(s_TypeInfoDefinitionTable[i]);
    }

    FreeAndNull((void**)&s_TypeInfoDefinitionTable);

    ProcessIl2CppTypeDefinitions(ClearTypeHandle, ClearGenericParameterHandle);

    vm::MetadataLoader::UnloadMetadataFile(s_GlobalMetadata);
    s_GlobalMetadataHeader = NULL;
    s_GlobalMetadata = NULL;
    s_GlobalMetadataEnd = NULL;

    s_GlobalMetadata_CodeRegistration = NULL;
    s_Il2CppMetadataRegistration = NULL;
}

void il2cpp::vm::GlobalMetadata::BuildIl2CppImage(Il2CppImage* image, ImageIndex imageIndex, AssemblyIndex* imageAssemblyIndex)
{
    const auto numImages = s_GlobalMetadataHeader->images.count;
    const auto* imagesDefinitions = (const char*)s_GlobalMetadata + s_GlobalMetadataHeader->images.offset;
    const auto serializedSize = s_GlobalMetadataHeader->images.size / numImages;

    const Il2CppImageDefinition imageDefinition = DeserializeImageDefinition(imagesDefinitions + serializedSize * imageIndex, s_SerializedIndexSizes);

    image->name = GetStringFromIndex(imageDefinition.nameIndex);

    *imageAssemblyIndex = imageDefinition.assemblyIndex;
    image->typeCount = imageDefinition.typeCount;
    image->exportedTypeCount = imageDefinition.exportedTypeCount;
    image->token = imageDefinition.token;
    image->customAttributeCount = imageDefinition.customAttributeCount;

    Il2CppImageGlobalMetadata* metadataImage = s_MetadataImagesTable + imageIndex;
    metadataImage->typeStart = imageDefinition.typeStart;

    // Field/property/event tokens are not stored per-member; they are reconstructed from a member's
    // position relative to its image's first field/property/event. Those per-image start indices are
    // precalculated and stored in the image definition (see AssemblyAndAttributeDataWriter).
    metadataImage->fieldStart = imageDefinition.fieldStart;
    metadataImage->propertyStart = imageDefinition.propertyStart;
    metadataImage->eventStart = imageDefinition.eventStart;
    metadataImage->methodStart = imageDefinition.methodStart;

    metadataImage->customAttributeStart = imageDefinition.customAttributeStart;
    metadataImage->entryPointIndex = imageDefinition.entryPointIndex;
    metadataImage->exportedTypeStart = imageDefinition.exportedTypeStart;
    metadataImage->image = image;
    metadataImage->invokerIndicesStart = imageDefinition.invokerIndicesStart;
    metadataImage->rgctxRangesStart = imageDefinition.rgctxRangesStart;
    metadataImage->rgctxRangesCount = imageDefinition.rgctxRangesCount;
    metadataImage->staticConstructorStart = imageDefinition.staticConstructorStart;
    metadataImage->staticConstructorCount = imageDefinition.staticConstructorCount;

    image->metadataHandle = reinterpret_cast<Il2CppMetadataImageHandle>(metadataImage);
}

Il2CppMetadataImageHandle Public_CreateImageHandle(const Il2CppImage* image, TypeDefinitionIndex typeStart, TypeDefinitionIndex exportedTypeStart,
    CustomAttributeIndex customAttributeStart, MethodIndex entryPointIndex)
{
    Il2CppImageGlobalMetadata* metadataImage = (Il2CppImageGlobalMetadata*)il2cpp::vm::MetadataCalloc(1, sizeof(Il2CppImageGlobalMetadata));
    metadataImage->typeStart = typeStart;
    metadataImage->customAttributeStart = customAttributeStart;
    metadataImage->entryPointIndex = entryPointIndex;
    metadataImage->exportedTypeStart = exportedTypeStart;
    metadataImage->image = image;
    return reinterpret_cast<Il2CppMetadataImageHandle>(metadataImage);
}

void il2cpp::vm::GlobalMetadata::BuildIl2CppAssembly(Il2CppAssembly* assembly, AssemblyIndex assemblyIndex, ImageIndex* assemblyImageIndex)
{
    const Il2CppAssemblyDefinition* assemblyDefinitions = (const Il2CppAssemblyDefinition*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->assemblies.offset);
    const Il2CppAssemblyDefinition* assemblyDefinition = assemblyDefinitions + assemblyIndex;

    assembly->token = assemblyDefinition->token;
    assembly->moduleToken = assemblyDefinition->moduleToken;
    assembly->referencedAssemblyStart = assemblyDefinition->referencedAssemblyStart;
    assembly->referencedAssemblyCount = assemblyDefinition->referencedAssemblyCount;

    Il2CppAssemblyName* assemblyName = &assembly->aname;
    const Il2CppAssemblyNameDefinition* assemblyNameDefinition = &assemblyDefinition->aname;

    assemblyName->name = GetStringFromIndex(assemblyNameDefinition->nameIndex);
    assemblyName->culture = GetStringFromIndex(assemblyNameDefinition->cultureIndex);
    assemblyName->public_key = (const uint8_t*)GetStringFromIndex(assemblyNameDefinition->publicKeyIndex);
    assemblyName->hash_alg = assemblyNameDefinition->hash_alg;
    assemblyName->hash_len = assemblyNameDefinition->hash_len;
    assemblyName->flags = assemblyNameDefinition->flags;
    assemblyName->major = assemblyNameDefinition->major;
    assemblyName->minor = assemblyNameDefinition->minor;
    assemblyName->build = assemblyNameDefinition->build;
    assemblyName->revision = assemblyNameDefinition->revision;
    memcpy(assemblyName->public_key_token, assemblyNameDefinition->public_key_token, sizeof(assemblyNameDefinition->public_key_token));

    *assemblyImageIndex = assemblyDefinition->imageIndex;
}

static const Il2CppImageGlobalMetadata* GetImageMetadata(const Il2CppImage* image)
{
    return reinterpret_cast<const Il2CppImageGlobalMetadata*>(image->metadataHandle);
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetAssemblyEntryPoint(const Il2CppImage* image)
{
    const Il2CppImageGlobalMetadata* imageMetadata = GetImageMetadata(image);

    if (imageMetadata == NULL || imageMetadata->entryPointIndex == -1)
        return NULL;

    return GetMethodInfoFromMethodDefinitionIndex(imageMetadata->entryPointIndex);
}

Il2CppMetadataTypeHandle il2cpp::vm::GlobalMetadata::GetAssemblyTypeHandle(const Il2CppImage* image, AssemblyTypeIndex index)
{
    const Il2CppImageGlobalMetadata* imageMetadata = GetImageMetadata(image);

    IL2CPP_ASSERT(index >= 0 && index < static_cast<AssemblyTypeIndex>(image->typeCount));
    TypeDefinitionIndex typeDefinitionIndex = imageMetadata->typeStart + index;
    return GetTypeHandleFromIndex(typeDefinitionIndex);
}

const Il2CppAssembly* il2cpp::vm::GlobalMetadata::GetReferencedAssembly(const Il2CppAssembly* assembly, int32_t referencedAssemblyTableIndex, const Il2CppAssembly assembliesTable[], int assembliesCount)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterAssembly(assembly))
    {
        return hybridclr::interop::HybridClrApi::GetReferencedAssembly(assembly, referencedAssemblyTableIndex);
    }
    IL2CPP_ASSERT(referencedAssemblyTableIndex < assembly->referencedAssemblyCount);

    referencedAssemblyTableIndex = assembly->referencedAssemblyStart + referencedAssemblyTableIndex;

    IL2CPP_ASSERT(
        referencedAssemblyTableIndex >= 0
        && referencedAssemblyTableIndex <= s_GlobalMetadataHeader->referencedAssemblies.size / static_cast<int32_t>(sizeof(int32_t))
    );
    const int32_t* referenceAssemblyIndicies = (const int32_t*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->referencedAssemblies.offset);
    return assembliesTable + referenceAssemblyIndicies[referencedAssemblyTableIndex];
}

Il2CppMetadataTypeHandle il2cpp::vm::GlobalMetadata::GetAssemblyExportedTypeHandle(const Il2CppImage* image, AssemblyExportedTypeIndex index)
{
    if (index == kTypeDefinitionIndexInvalid)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterImage(image))
    {
        return hybridclr::interop::HybridClrApi::GetAssemblyExportedTypeHandle(image, index);
    }

    IL2CPP_ASSERT(index >= 0 && index < static_cast<AssemblyExportedTypeIndex>(image->exportedTypeCount));

    const Il2CppImageGlobalMetadata* imageMetadata = GetImageMetadata(image);

    int32_t exportedTypeIndex = imageMetadata->exportedTypeStart + index;

    IL2CPP_ASSERT(
        exportedTypeIndex >= 0
        && exportedTypeIndex < s_GlobalMetadataHeader->exportedTypeDefinitions.size / static_cast<int32_t>(sizeof(TypeDefinitionIndex))
    );
    TypeDefinitionIndex* exportedTypes = (TypeDefinitionIndex*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->exportedTypeDefinitions.offset);
    TypeDefinitionIndex typeDefinitionIndex =  *(exportedTypes + exportedTypeIndex);

    return GetTypeHandleFromIndex(typeDefinitionIndex);
}

static TypeDefinitionIndex GetIndexForTypeDefinitionInternal(const Il2CppMetadataTypeHandle typeHandle)
{
    IL2CPP_ASSERT(typeHandle);
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(typeHandle))
    {
        return hybridclr::interop::HybridClrApi::GetEncodedTypeDefinitionIndexFromTypeHandle(typeHandle);
    }
    const auto numTypeDefinitions = s_GlobalMetadataHeader->typeDefinitions.count;
    const auto typeDefinitionSize = s_GlobalMetadataHeader->typeDefinitions.size / numTypeDefinitions;
    const auto* typeDefinitions = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->typeDefinitions.offset;
    const auto* typeDefinition = reinterpret_cast<const char*>(typeHandle);

    IL2CPP_ASSERT(
        typeDefinition >= typeDefinitions
        && typeDefinition < typeDefinitions + s_GlobalMetadataHeader->typeDefinitions.size
    );

    ptrdiff_t index = (typeDefinition - typeDefinitions) / typeDefinitionSize;
    IL2CPP_ASSERT(index < numTypeDefinitions);
    return static_cast<TypeDefinitionIndex>(index);
}

TypeDefinitionIndex Public_GetTypeDefinitionIndexFromTypeHandle(Il2CppMetadataTypeHandle handle)
{
    return GetIndexForTypeDefinitionInternal(handle);
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetTypeInfoFromTypeDefinitionIndex(TypeDefinitionIndex index)
{
    if (index == kTypeIndexInvalid)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetClassFromTypeDefinitionIndex(index);
    }

    IL2CPP_ASSERT(index >= 0 && index < s_GlobalMetadataHeader->typeDefinitions.count);

    return utils::InitOnce(&s_TypeInfoDefinitionTable[index], &il2cpp::vm::g_MetadataLock, [index](il2cpp::os::FastAutoLock& _) { return FromTypeDefinition(index); });
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetTypeInfoFromHandle(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        return hybridclr::interop::HybridClrApi::GetClassFromTypeHandle(handle);
    }
    return GetTypeInfoFromTypeDefinitionIndex(GetIndexForTypeDefinitionInternal(handle));
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetTypeInfoFromHandle_OnlyCached(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        return hybridclr::interop::HybridClrApi::GetClassFromTypeHandle_OnlyCached(handle);
    }
    TypeDefinitionIndex index = GetIndexForTypeDefinitionInternal(handle);
    return s_TypeInfoDefinitionTable[index];
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetTypeInfoFromType(const Il2CppType* type)
{
    return GetTypeInfoFromHandle(type->data.typeHandle);
}

Il2CppTypeNameInfo il2cpp::vm::GlobalMetadata::GetTypeNameInfoFromType(const Il2CppType* type)
{
    Il2CppTypeNameInfo nameInfo = {};
    Il2CppClass* klass = NULL;

    // Fast case lookup an already cached Il2CppClass
    // For class, struct and generic instances don't create a new Il2CppClasss
    switch (type->type)
    {
        case IL2CPP_TYPE_BOOLEAN:
        case IL2CPP_TYPE_CHAR:
        case IL2CPP_TYPE_CLASS:
        case IL2CPP_TYPE_ENUM:
        case IL2CPP_TYPE_I1:
        case IL2CPP_TYPE_I2:
        case IL2CPP_TYPE_I4:
        case IL2CPP_TYPE_I8:
        case IL2CPP_TYPE_I:
        case IL2CPP_TYPE_OBJECT:
        case IL2CPP_TYPE_R4:
        case IL2CPP_TYPE_R8:
        case IL2CPP_TYPE_STRING:
        case IL2CPP_TYPE_TYPEDBYREF:
        case IL2CPP_TYPE_U1:
        case IL2CPP_TYPE_U2:
        case IL2CPP_TYPE_U4:
        case IL2CPP_TYPE_U8:
        case IL2CPP_TYPE_U:
        case IL2CPP_TYPE_VALUETYPE:
        case IL2CPP_TYPE_VOID:
            // HybridCLR's pooled primitive types have no metadata handle.
            klass = type->data.typeHandle != nullptr
                ? GetTypeInfoFromType_OnlyCached(type)
                : Class::FromIl2CppTypeEnum(type->type);
            if (!klass)
            {
                // Build the name info directly from the metadata information
                const auto handle = type->data.typeHandle;
                const Il2CppTypeDefinition typeDefinition = hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle)
                    ? *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle)
                    : DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
                nameInfo.namespaze = GetStringFromIndex(typeDefinition.namespaceIndex);
                nameInfo.name = GetStringFromIndex(typeDefinition.nameIndex);
                nameInfo.image = GetImageForTypeDefinitionIndex(GetIndexForTypeDefinitionInternal(type->data.typeHandle));
                nameInfo.genericContainerHandle = GetGenericContainerFromIndex(typeDefinition.genericContainerIndex);
                nameInfo.isGeneric = typeDefinition.genericContainerIndex != kGenericContainerIndexInvalid;     // generic if we have a generic container
                if (typeDefinition.declaringTypeIndex != kTypeIndexInvalid)
                    nameInfo.declaringType = il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(typeDefinition.declaringTypeIndex);
            }

            break;
        case IL2CPP_TYPE_GENERICINST:
            klass = GenericClass::GetClass_CachedOnly(type->data.generic_class);
            if (!klass)
            {
                const Il2CppType* gtd = Type::GetGenericTypeDefinition(type);
                nameInfo = GetTypeNameInfoFromType(gtd);
                if (nameInfo.declaringType)
                    nameInfo.declaringType = metadata::GenericMetadata::InflateIfNeeded(nameInfo.declaringType, GenericClass::GetInstance(type->data.generic_class), false);
            }
            break;
        default:
            klass = NULL;
            IL2CPP_ASSERT(false && "Unhandled GetTypeNameInfoFromType case");
            break;
    }

    if (klass)
    {
        nameInfo.namespaze = klass->namespaze;
        nameInfo.name = klass->name;
        nameInfo.image = klass->image;
        if (klass->declaringType)
            nameInfo.declaringType = il2cpp::vm::Class::GetType(klass->declaringType);
        nameInfo.genericContainerHandle = klass->genericContainerHandle;
        nameInfo.isGeneric = klass->is_generic;
    }

    return nameInfo;
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetTypeInfoFromType_OnlyCached(const Il2CppType* type)
{
    return GetTypeInfoFromHandle_OnlyCached(type->data.typeHandle);
}

const Il2CppType* Public_GetInterfaceFromOffset(Il2CppMetadataTypeHandle typeHandle, const TypeInterfaceIndex offset)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(typeHandle))
    {
        return hybridclr::interop::HybridClrApi::GetInterfaceIl2CppTypeFromOffset(typeHandle, offset);
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(typeHandle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(offset >= 0 && offset < typeDefinition.interfaces_count);

    const InterfacesIndex index = typeDefinition.interfacesStart + offset;
    const auto typeIndexSize = s_SerializedIndexSizes.typeIndex;
    const auto numInterfaces = s_GlobalMetadataHeader->interfaces.size / typeIndexSize;

    IL2CPP_ASSERT(index >= 0 && index < numInterfaces);
    const auto* interfaceIndices = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->interfaces.offset;

    return il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(DeserializeIndex<TypeIndex>(interfaceIndices + index * typeIndexSize, typeIndexSize));
}

const Il2CppType* il2cpp::vm::GlobalMetadata::GetInterfaceFromOffset(const Il2CppClass* klass, const TypeInterfaceIndex offset)
{
    return Public_GetInterfaceFromOffset(klass->typeMetadataHandle, offset);
}

Il2CppInterfaceOffsetInfo Public_GetInterfaceOffsetInfo(Il2CppMetadataTypeHandle typeHandle, const TypeInterfaceOffsetIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(typeHandle))
    {
        return hybridclr::interop::HybridClrApi::GetInterfaceOffsetInfo(typeHandle, index);
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(typeHandle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(index >= 0 && index < typeDefinition.interface_offsets_count);

    const auto relativeIndex = index + typeDefinition.interfaceOffsetsStart;
    const auto numInterfaceOffsets = s_GlobalMetadataHeader->interfaceOffsets.count;
    const auto interfaceOffsetSize = s_GlobalMetadataHeader->interfaceOffsets.size / numInterfaceOffsets;
    IL2CPP_ASSERT(relativeIndex >= 0 && relativeIndex < numInterfaceOffsets);
    const auto* interfaceOffsets = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->interfaceOffsets.offset;
    const Il2CppInterfaceOffsetPair interfaceOffset = DeserializeInterfaceOffsetPair(
        interfaceOffsets + relativeIndex * interfaceOffsetSize,
        s_SerializedIndexSizes
    );

    return
        {
            il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(interfaceOffset.interfaceTypeIndex),
            interfaceOffset.offset
        };
}

Il2CppInterfaceOffsetInfo il2cpp::vm::GlobalMetadata::GetInterfaceOffsetInfo(const Il2CppClass* klass, const TypeInterfaceOffsetIndex index)
{
    return Public_GetInterfaceOffsetInfo(klass->typeMetadataHandle, index);
}

Il2CppMetadataTypeHandle il2cpp::vm::GlobalMetadata::GetTypeHandleFromIndex(TypeDefinitionIndex typeIndex)
{
    if (typeIndex == kTypeDefinitionIndexInvalid)
        return NULL;

    return GetTypeHandle(typeIndex);
}

Il2CppMetadataTypeHandle il2cpp::vm::GlobalMetadata::GetTypeHandleFromType(const Il2CppType* type)
{
    IL2CPP_ASSERT(type->type == IL2CPP_TYPE_CLASS || type->type == IL2CPP_TYPE_VALUETYPE);
    return type->data.typeHandle;
}


Il2CppTypeDefinition Public_GetTypeDefinitionFromTypeHandle(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        return *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle);
    }
    Il2CppTypeDefinition type = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    const TypeDefinitionIndex index = GetIndexForTypeDefinitionInternal(handle);
    const auto* image = GetImageMetadataForTypeDefinitionIndex(index);
    type.token = IL2CPP_TOKEN_TYPE_DEF | (index - image->typeStart + 1);
    return type;
}

bool il2cpp::vm::GlobalMetadata::TypeIsNested(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        const Il2CppTypeDefinition& typeDefinition = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle);
        return typeDefinition.declaringTypeIndex != kTypeIndexInvalid;
    }
    const auto typeDefinition = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    return typeDefinition.declaringTypeIndex != kTypeIndexInvalid;
}

bool il2cpp::vm::GlobalMetadata::TypeIsValueType(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        const Il2CppTypeDefinition& typeDefinition = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle);
        return (typeDefinition.bitfield >> (kBitIsValueType - 1)) & 0x1;
    }
    const auto typeDefinition = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    return (typeDefinition.bitfield >> (kBitIsValueType - 1)) & 0x1;
}

bool il2cpp::vm::GlobalMetadata::StructLayoutPackIsDefault(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        const Il2CppTypeDefinition& typeDefinition = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle);
        return (typeDefinition.bitfield >> (kPackingSizeIsDefault - 1)) & 0x1;
    }
    const auto typeDefinition = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    return (typeDefinition.bitfield >> (kPackingSizeIsDefault - 1)) & 0x1;
}

bool il2cpp::vm::GlobalMetadata::StructLayoutSizeIsDefault(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        const Il2CppTypeDefinition& typeDefinition = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle);
        return (typeDefinition.bitfield >> (kClassSizeIsDefault - 1)) & 0x1;
    }
    const auto typeDefinition = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    return (typeDefinition.bitfield >> (kClassSizeIsDefault - 1)) & 0x1;
}

bool il2cpp::vm::GlobalMetadata::HasCctor(Il2CppMetadataTypeHandle handle)
{
    const auto typeDefinition = hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle)
        ? *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle)
        : DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    return (typeDefinition.bitfield >> (kBitHasStaticConstructor - 1)) & 0x1;
}

std::pair<const char*, const char*> il2cpp::vm::GlobalMetadata::GetTypeNamespaceAndName(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        const Il2CppTypeDefinition& typeDefinition = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle);
        return std::make_pair(GetStringFromIndex(typeDefinition.namespaceIndex), GetStringFromIndex(typeDefinition.nameIndex));
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    return std::make_pair
        (
        GetStringFromIndex(typeDefinition.namespaceIndex),
        GetStringFromIndex(typeDefinition.nameIndex)
        );
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetNestedTypeFromOffset(const Il2CppClass* klass, TypeNestedTypeIndex offset)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle))
    {
        return hybridclr::interop::HybridClrApi::GetNestedTypeFromOffset(klass->typeMetadataHandle, offset);
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(klass->typeMetadataHandle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(offset >= 0 && offset < typeDefinition.nested_type_count);

    NestedTypeIndex index = typeDefinition.nestedTypesStart + offset;

    IL2CPP_ASSERT(
        index >= 0
        && index <= s_GlobalMetadataHeader->nestedTypes.size / static_cast<int32_t>(sizeof(TypeDefinitionIndex))
    );

    const TypeDefinitionIndex* nestedTypeIndices = (const TypeDefinitionIndex*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->nestedTypes.offset);

    return GetTypeInfoFromTypeDefinitionIndex(nestedTypeIndices[index]);
}

Il2CppMetadataTypeHandle il2cpp::vm::GlobalMetadata::GetNestedTypes(Il2CppMetadataTypeHandle handle, void** iter)
{
    if (!iter)
        return NULL;
    
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        return hybridclr::interop::HybridClrApi::GetNestedTypes(handle, iter);
    }

    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);

    const TypeDefinitionIndex* nestedTypeIndices = (const TypeDefinitionIndex*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->nestedTypes.offset);

    if (!*iter)
    {
        if (typeDefinition.nested_type_count == 0)
            return NULL;

        *iter = (void*)(nestedTypeIndices + typeDefinition.nestedTypesStart);
        return GetTypeHandleFromIndex(nestedTypeIndices[typeDefinition.nestedTypesStart]);
    }

    TypeDefinitionIndex* nestedTypeAddress = (TypeDefinitionIndex*)*iter;
    nestedTypeAddress++;
    ptrdiff_t index = nestedTypeAddress - nestedTypeIndices;

    if (index < typeDefinition.nestedTypesStart + typeDefinition.nested_type_count)
    {
        *iter = nestedTypeAddress;
        return GetTypeHandleFromIndex(*nestedTypeAddress);
    }

    return NULL;
}

static void InitializeCustomAttributesCaches(void* param)
{
    s_CustomAttributesCount = 0;
    for (int i = 0; i < s_MetadataImagesCount; i++)
    {
        s_CustomAttributesCount += s_MetadataImagesTable[i].image->customAttributeCount;
    }
}

static int CompareTokens(const void* pkey, const void* pelem)
{
    return (int)(((Il2CppCustomAttributeDataRange*)pkey)->token - ((Il2CppCustomAttributeDataRange*)pelem)->token);
}

static const Il2CppImageGlobalMetadata* GetImageForCustomAttributeIndex(CustomAttributeIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return (const Il2CppImageGlobalMetadata*)hybridclr::interop::HybridClrApi::GetImageForCustomAttributeIndex(index);
    }
    for (int32_t imageIndex = 0; imageIndex < s_MetadataImagesCount; imageIndex++)
    {
        const Il2CppImageGlobalMetadata* imageMetadta = s_MetadataImagesTable + imageIndex;
        IL2CPP_ASSERT(index >= 0);
        if (
            index >= imageMetadta->customAttributeStart
            && index < (imageMetadta->customAttributeStart + static_cast<CustomAttributeIndex>(imageMetadta->image->customAttributeCount))
        )
            return imageMetadta;
    }

    IL2CPP_ASSERT(0 && "Failed to find owning image for custom attribute index");
    return NULL;
}

static CustomAttributeIndex GetCustomAttributeIndex(const Il2CppCustomAttributeDataRange* attrDataRange)
{
    if (attrDataRange == NULL)
        return kCustomAttributeIndexInvalid;

    if (hybridclr::interop::HybridClrApi::IsInterpreterCustomAttributeHandle(reinterpret_cast<Il2CppMetadataCustomAttributeHandle>(attrDataRange)))
    {
        return hybridclr::interop::HybridClrApi::GetCustomAttributeIndexFromHandle(reinterpret_cast<Il2CppMetadataCustomAttributeHandle>(attrDataRange));
    }
    const Il2CppCustomAttributeDataRange* attributeTypeRangeStart = MetadataOffset<const Il2CppCustomAttributeDataRange*>(s_GlobalMetadata, s_GlobalMetadataHeader->attributeDataRanges.offset, 0);

    CustomAttributeIndex index = (CustomAttributeIndex)(attrDataRange - attributeTypeRangeStart);

    IL2CPP_ASSERT(index >= 0 && index < (CustomAttributeIndex)(s_GlobalMetadataHeader->attributeDataRanges.size / sizeof(Il2CppCustomAttributeDataRange)));

    return index;
}

static const Il2CppImage* GetCustomAttributeImageFromHandle(Il2CppMetadataCustomAttributeHandle handle)
{
    if (handle == NULL)
        return NULL;
    if (hybridclr::interop::HybridClrApi::IsInterpreterCustomAttributeHandle(handle))
    {
        const Il2CppMetadataImageHandle imageHandle = hybridclr::interop::HybridClrApi::GetImageForCustomAttributeHandle(handle);
        return ((const Il2CppImageGlobalMetadata*)imageHandle)->image;
    }

    const Il2CppCustomAttributeDataRange *dataRange = reinterpret_cast<const Il2CppCustomAttributeDataRange*>(handle);

    CustomAttributeIndex index = GetCustomAttributeIndex(dataRange);
    const Il2CppImageGlobalMetadata* imageMetadata = GetImageForCustomAttributeIndex(index);
    if (imageMetadata == NULL)
        return NULL;

    return imageMetadata->image;
}

static CustomAttributeIndex GetCustomAttributeIndex(const Il2CppImage* image, uint32_t token)
{
    const Il2CppCustomAttributeDataRange* attrDataRange = reinterpret_cast<const Il2CppCustomAttributeDataRange*>(il2cpp::vm::GlobalMetadata::GetCustomAttributeTypeToken(image, token));
    return GetCustomAttributeIndex(attrDataRange);
}

Il2CppMetadataCustomAttributeHandle il2cpp::vm::GlobalMetadata::GetCustomAttributeTypeToken(const Il2CppImage* image, uint32_t token)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterImage(image))
    {
        return hybridclr::interop::HybridClrApi::GetCustomAttributeHandleFromToken(image, token);
    }
    const Il2CppCustomAttributeDataRange* attributeTypeRange = MetadataOffset<const Il2CppCustomAttributeDataRange*>(s_GlobalMetadata, s_GlobalMetadataHeader->attributeDataRanges.offset, 0);

    Il2CppCustomAttributeDataRange key = {0};
    key.token = token;

    const Il2CppImageGlobalMetadata* imageMetadata = GetImageMetadata(image);
    const Il2CppCustomAttributeDataRange* res = (const Il2CppCustomAttributeDataRange*)bsearch(&key, attributeTypeRange + imageMetadata->customAttributeStart, image->customAttributeCount, sizeof(Il2CppCustomAttributeDataRange), CompareTokens);
    return reinterpret_cast<Il2CppMetadataCustomAttributeHandle>(res);
}

static il2cpp::metadata::CustomAttributeDataReader CreateCustomAttributeDataReader(Il2CppMetadataCustomAttributeHandle handle, const Il2CppImage* image)
{
    if (handle == NULL)
        return il2cpp::metadata::CustomAttributeDataReader::Empty();

    if (hybridclr::interop::HybridClrApi::IsInterpreterImage(image))
    {
        return hybridclr::interop::HybridClrApi::CreateCustomAttributeDataReader(handle, image);
    }

    Il2CppCustomAttributeDataRange* range = (Il2CppCustomAttributeDataRange*)handle;
    const Il2CppCustomAttributeDataRange* next = range + 1;

    void* start = MetadataOffset<uint8_t*>(s_GlobalMetadata, s_GlobalMetadataHeader->attributeData.offset, range->startOffset);
    void* end = MetadataOffset<uint8_t*>(s_GlobalMetadata, s_GlobalMetadataHeader->attributeData.offset, next->startOffset);

    return il2cpp::metadata::CustomAttributeDataReader(image, start, end);
}

il2cpp::metadata::CustomAttributeDataReader il2cpp::vm::GlobalMetadata::GetCustomAttributeDataReader(const Il2CppImage* image, uint32_t token)
{
    return CreateCustomAttributeDataReader(GetCustomAttributeTypeToken(image, token), image);
}

il2cpp::metadata::CustomAttributeDataReader il2cpp::vm::GlobalMetadata::GetCustomAttributeDataReader(Il2CppMetadataCustomAttributeHandle handle)
{
    return CreateCustomAttributeDataReader(handle, GetCustomAttributeImageFromHandle(handle));
}

const MethodInfo* Public_GetMethodInfoFromVTableSlot(Il2CppMetadataTypeHandle typeHandle, int32_t vTableSlot)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(typeHandle))
    {
        return hybridclr::interop::HybridClrApi::GetMethodInfoFromVTableSlot(typeHandle, vTableSlot);
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(typeHandle, s_SerializedIndexSizes);

    uint32_t index = typeDefinition.vtableStart + vTableSlot;
    IL2CPP_ASSERT(index >= 0 && index <= s_GlobalMetadataHeader->vtableMethods.size / sizeof(EncodedMethodIndex));
    const EncodedMethodIndex* vTableMethodReferences = (const EncodedMethodIndex*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->vtableMethods.offset);
    EncodedMethodIndex vTableMethodReference = vTableMethodReferences[index];
    return il2cpp::vm::GlobalMetadata::GetMethodInfoFromEncodedIndex(vTableMethodReference, IL2CPP_RGCTX_INIT_MODE_DISABLE);
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetMethodInfoFromVTableSlot(const Il2CppClass* klass, int32_t vTableSlot)
{
    return Public_GetMethodInfoFromVTableSlot(klass->typeMetadataHandle, vTableSlot);
}

static int CompareFieldDefaultValues(const void* pkey, const void* pelem)
{
    const auto element = DeserializeFieldDefaultValue(static_cast<const char*>(pelem), s_SerializedIndexSizes);
    return (int)(((Il2CppFieldDefaultValue*)pkey)->fieldIndex - element.fieldIndex);
}

static const uint8_t* GetFieldDefaultValueEntry(const FieldInfo* field)
{
    Il2CppClass* parent = field->parent;
    FieldIndex fieldIndex = (FieldIndex)(field - parent->fields);

    if (il2cpp::vm::Type::IsGenericInstance(&parent->byval_arg))
        parent = il2cpp::vm::GenericClass::GetTypeDefinition(parent->generic_class);

    if (hybridclr::interop::HybridClrApi::IsInterpreterKlass(parent))
    {
        return (const uint8_t*)hybridclr::interop::HybridClrApi::GetFieldDefaultValueEntry(parent->typeMetadataHandle, fieldIndex);
    }

    const Il2CppTypeDefinition parentTypeDefinition = DeserializeTypeDefinition(parent->typeMetadataHandle, s_SerializedIndexSizes);
    fieldIndex += parentTypeDefinition.fieldStart;

    Il2CppFieldDefaultValue key;
    key.fieldIndex = fieldIndex;

    const auto *start = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->fieldDefaultValues.offset;
    const auto numFieldDefaultValues = s_GlobalMetadataHeader->fieldDefaultValues.count;
    if (numFieldDefaultValues <= 0)
        return NULL;

    const auto serializedObjectSize = s_GlobalMetadataHeader->fieldDefaultValues.size / numFieldDefaultValues;
    const auto* res = static_cast<const uint8_t*>(bsearch(&key, start, numFieldDefaultValues, serializedObjectSize, CompareFieldDefaultValues));
    return res;
}

static const uint8_t* GetFieldOrParameterDefaultValue(DefaultValueDataIndex index)
{
    if (index == kDefaultValueIndexNull)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetFieldOrParameterDefalutValue(index);
    }

    IL2CPP_ASSERT(index >= 0 && index <= (DefaultValueDataIndex)(s_GlobalMetadataHeader->fieldAndParameterDefaultValueData.size / sizeof(uint8_t)));

    const uint8_t* defaultValuesData =  (const uint8_t*)((const char*)s_GlobalMetadata + s_GlobalMetadataHeader->fieldAndParameterDefaultValueData.offset);
    return defaultValuesData + static_cast<uint32_t>(index);
}

const uint8_t* il2cpp::vm::GlobalMetadata::GetFieldDefaultValue(const FieldInfo* field, const Il2CppType** type)
{
    const auto* ptr = GetFieldDefaultValueEntry(field);

    if (ptr != NULL)
    {
        if (hybridclr::interop::HybridClrApi::IsInterpreterKlass(field->parent))
        {
            const Il2CppFieldDefaultValue& entry = *(const Il2CppFieldDefaultValue*)ptr;
            *type = GetIl2CppTypeFromIndex(entry.typeIndex);
            return GetFieldOrParameterDefaultValue(entry.dataIndex);
        }
        const Il2CppFieldDefaultValue entry = DeserializeFieldDefaultValue(reinterpret_cast<const char*>(ptr), s_SerializedIndexSizes);
        *type = GetIl2CppTypeFromIndex(entry.typeIndex);
        return GetFieldOrParameterDefaultValue(entry.dataIndex);
    }

    return NULL;
}

static int CompareParameterDefaultValues(const void* pkey, const void* pelem)
{
    const auto element = DeserializeParameterDefaultValue(static_cast<const char*>(pelem), s_SerializedIndexSizes);
    return (int)(((Il2CppParameterDefaultValue*)pkey)->parameterIndex - element.parameterIndex);
}

static const uint8_t* GetParameterDefaultValueEntry(const MethodInfo* method, const int32_t parameterPosition)
{
    // Inflated methods have no metadata handle, only their definition does. That includes a generic method
    // definition on a generic instance type, which is inflated but is not a generic instance.
    if (il2cpp::vm::Method::IsInflated(method))
        method = il2cpp::vm::MetadataCache::GetGenericMethodDefinition(method);

    IL2CPP_ASSERT(!il2cpp::vm::Method::IsInflated(method));

    if (method->methodMetadataHandle == NULL)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(method->methodMetadataHandle))
    {
        return (const uint8_t*)hybridclr::interop::HybridClrApi::GetParameterDefaultValueEntry(method->methodMetadataHandle, parameterPosition);
    }

    const Il2CppMethodDefinition methodDefinition = DeserializeMethodDefinition(method->methodMetadataHandle, s_SerializedIndexSizes);
    ParameterIndex parameterIndex = methodDefinition.parameterStart + parameterPosition;
    Il2CppParameterDefaultValue key;
    key.parameterIndex = parameterIndex;

    const auto *start = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->parameterDefaultValues.offset;
    const auto numParamDefaultValues = s_GlobalMetadataHeader->parameterDefaultValues.count;
    const auto serializedObjectSize = s_GlobalMetadataHeader->parameterDefaultValues.size / numParamDefaultValues;
    const auto* res = static_cast<const uint8_t*>(bsearch(&key, start, numParamDefaultValues, serializedObjectSize, CompareParameterDefaultValues));
    return res;
}

const uint8_t* il2cpp::vm::GlobalMetadata::GetParameterDefaultValue(const MethodInfo* method, int32_t parameterPosition, const Il2CppType** type, bool* isExplicitlySetNullDefaultValue)
{
    *isExplicitlySetNullDefaultValue = false;
    const auto* ptr = GetParameterDefaultValueEntry(method, parameterPosition);

    if (ptr != NULL)
    {
        if (hybridclr::interop::HybridClrApi::IsInterpreterKlass(method->klass))
        {
            const Il2CppParameterDefaultValue& entry = *(const Il2CppParameterDefaultValue*)ptr;
            *type = GetIl2CppTypeFromIndex(entry.typeIndex);
            *isExplicitlySetNullDefaultValue = entry.dataIndex == kDefaultValueIndexNull;
            return GetFieldOrParameterDefaultValue(entry.dataIndex);
        }
        const Il2CppParameterDefaultValue entry = DeserializeParameterDefaultValue(reinterpret_cast<const char*>(ptr), s_SerializedIndexSizes);
        *type = GetIl2CppTypeFromIndex(entry.typeIndex);
        *isExplicitlySetNullDefaultValue = entry.dataIndex == kDefaultValueIndexNull;
        return GetFieldOrParameterDefaultValue(entry.dataIndex);
    }

    return NULL;
}

static TypeDefinitionIndex GetIndexForTypeDefinition(const Il2CppClass* klass)
{
    return GetIndexForTypeDefinitionInternal(klass->typeMetadataHandle);
}

uint32_t il2cpp::vm::GlobalMetadata::GetFieldOffset(const Il2CppClass* klass, int32_t fieldIndexInType, FieldInfo* field)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle))
    {
        return hybridclr::interop::HybridClrApi::GetFieldOffset(klass->typeMetadataHandle, fieldIndexInType);
    }
    const auto typeDefIndex = GetIndexForTypeDefinition(klass);
    IL2CPP_ASSERT(typeDefIndex <= s_Il2CppMetadataRegistration->typeDefinitionsSizesCount);
    int32_t offset = s_Il2CppMetadataRegistration->fieldOffsets[typeDefIndex][fieldIndexInType];
    return offset;
}

static int CompareFieldMarshaledSize(const void* pkey, const void* pelem)
{
    const auto element = DeserializeFieldMarshaledSize(static_cast<const char*>(pelem), s_SerializedIndexSizes);
    return (int)(((Il2CppFieldMarshaledSize*)pkey)->fieldIndex - element.fieldIndex);
}

int il2cpp::vm::GlobalMetadata::GetFieldMarshaledSizeForField(const FieldInfo* field)
{
    Il2CppClass* parent = field->parent;
    if (hybridclr::interop::HybridClrApi::IsInterpreterKlass(parent))
    {
        return hybridclr::interop::HybridClrApi::GetFieldMarshaledSizeForField(field);
    }
    size_t fieldIndex = (field - parent->fields);

    if (il2cpp::vm::Type::IsGenericInstance(&parent->byval_arg))
        parent = il2cpp::vm::GenericClass::GetTypeDefinition(parent->generic_class);

    const Il2CppTypeDefinition parentTypeDefinition = DeserializeTypeDefinition(parent->typeMetadataHandle, s_SerializedIndexSizes);
    fieldIndex += parentTypeDefinition.fieldStart;

    const auto *start = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->fieldMarshaledSizes.offset;

    Il2CppFieldMarshaledSize key;
    key.fieldIndex = (FieldIndex)fieldIndex;
    const auto numFieldMarshaledSizes = s_GlobalMetadataHeader->fieldMarshaledSizes.count;
    const auto serializedObjectSize = s_GlobalMetadataHeader->fieldMarshaledSizes.size / numFieldMarshaledSizes;
    const auto* res = static_cast<const char*>(
        bsearch(&key, start, numFieldMarshaledSizes, serializedObjectSize, CompareFieldMarshaledSize)
    );

    if (res != NULL)
        return DeserializeFieldMarshaledSize(res, s_SerializedIndexSizes).size;
    return -1;
}

static int CompareTypeIndexAndLength(const void* pkey, const void* pelem)
{
    const auto elem = DeserializeTypeIndexAndLength(static_cast<const char*>(pelem), s_SerializedIndexSizes);
    return (int)(((Il2CppTypeIndexAndLength*)pkey)->typeIndex - elem.typeIndex);
}

static int32_t GetLengthForTypeFromSection(const Il2CppType* type, Il2CppSectionMetadata section)
{
    // data.typeHandle is only valid for a type definition; a generic instance's data is its generic_class
    IL2CPP_ASSERT(type->type == IL2CPP_TYPE_CLASS || type->type == IL2CPP_TYPE_VALUETYPE);

    uint32_t typeIndex = GetIndexForTypeDefinitionInternal(type->data.typeHandle);

    Il2CppTypeIndexAndLength key;
    key.typeIndex = typeIndex;

    const auto* start = (const char*)s_GlobalMetadata + section.offset;
    const auto count = section.count;
    if (count <= 0)
        return -1;

    const auto* res = (const char*)bsearch(
        &key,
        start,
        count,
        section.size / count,
        CompareTypeIndexAndLength
    );

    if (res != NULL)
    {
        const auto deserializedResult = DeserializeTypeIndexAndLength(res, s_SerializedIndexSizes);
        return deserializedResult.length;
    }
    return -1;
}

int32_t il2cpp::vm::GlobalMetadata::GetInlineArrayLengthForType(const Il2CppType* type)
{
    return GetLengthForTypeFromSection(type, s_GlobalMetadataHeader->typeInlineArrays);
}

int32_t il2cpp::vm::GlobalMetadata::GetExplicitSizeForType(const Il2CppType* type)
{
    // A generic instance has the Size of its generic type definition
    if (type->type == IL2CPP_TYPE_GENERICINST)
        type = type->data.generic_class->type;

    if (type->type == IL2CPP_TYPE_CLASS || type->type == IL2CPP_TYPE_VALUETYPE)
        return GetLengthForTypeFromSection(type, s_GlobalMetadataHeader->typeExplicitSizes);

    return -1;
}

static const Il2CppFieldDefinition GetFieldDefinitionFromIndex(const Il2CppImage* image, const FieldIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return *hybridclr::interop::HybridClrApi::GetFieldDefinitionFromIndex(index);
    }
    const auto numFields = s_GlobalMetadataHeader->fields.count;
    const auto fieldSize = s_GlobalMetadataHeader->fields.size / numFields;
    IL2CPP_ASSERT(index >= 0 && index < numFields);
    const auto* fields = (const char*)s_GlobalMetadata + s_GlobalMetadataHeader->fields.offset;
    return DeserializeFieldDefinition(fields + index * fieldSize, s_SerializedIndexSizes);
}

Il2CppFieldDefinition Public_GetFieldDefinitionFromIndex(FieldIndex index)
{
    return GetFieldDefinitionFromIndex(nullptr, index);
}

Il2CppMetadataFieldInfo Public_GetAOTFieldInfo(const Il2CppImage* image, FieldIndex globalFieldIndex)
{
    const Il2CppFieldDefinition fieldDefinition = GetFieldDefinitionFromIndex(image, globalFieldIndex);

    // The field's metadata token is not stored per-field. It is reconstructed from the field's position
    // within its image's block of fields. RID is 1-based, hence the + 1.
    const auto* imageMetadata = GetImageMetadata(image);
    const uint32_t token = IL2CPP_TOKEN_FIELD_DEF | (globalFieldIndex - imageMetadata->fieldStart + 1);

    return {
            il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(fieldDefinition.typeIndex),
            GetStringFromIndex(fieldDefinition.nameIndex),
            token
    };
}

Il2CppMetadataFieldInfo il2cpp::vm::GlobalMetadata::GetFieldInfo(const Il2CppClass* klass, TypeFieldIndex fieldIndex)
{
    IL2CPP_ASSERT(klass->typeMetadataHandle != NULL);
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle))
    {
        const Il2CppFieldDefinition& fieldDefinition = *hybridclr::interop::HybridClrApi::GetFieldDefinitionFromIndex(klass->typeMetadataHandle, fieldIndex);
        return {
            GetIl2CppTypeFromIndex(fieldDefinition.typeIndex),
            GetStringFromIndex(fieldDefinition.nameIndex),
            fieldDefinition.token
        };
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(klass->typeMetadataHandle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(fieldIndex >= 0 && fieldIndex < typeDefinition.field_count);
    IL2CPP_ASSERT(typeDefinition.fieldStart != kFieldIndexInvalid);

    return Public_GetAOTFieldInfo(klass->image, typeDefinition.fieldStart + fieldIndex);
}

static uint16_t GetParameterCount(Il2CppMethodDefinition methodDefinition)
{
    const char* methodSigBlob = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methodSigs.offset;
    const char* ptr = methodSigBlob + methodDefinition.methodSigOffset;
    ReadIndex<TypeIndex>(ptr, s_SerializedIndexSizes.typeIndex); // skip return type
    return (uint16_t)il2cpp::utils::ReadCompressedUInt32(&ptr);
}

static TypeIndex GetReturnTypeIndex(const Il2CppMethodDefinition& methodDefinition)
{
    const char* methodSigBlob = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methodSigs.offset;
    const char* ptr = methodSigBlob + methodDefinition.methodSigOffset;
    return ReadIndex<TypeIndex>(ptr, s_SerializedIndexSizes.typeIndex);
}

static TypeIndex GetParameterTypeIndex(const Il2CppMethodDefinition& methodDefinition, int paramIndex)
{
    const char* methodSigBlob = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methodSigs.offset;
    const char* ptr = methodSigBlob + methodDefinition.methodSigOffset;
    ReadIndex<TypeIndex>(ptr, s_SerializedIndexSizes.typeIndex); // skip return type
    uint32_t paramCount = il2cpp::utils::ReadCompressedUInt32(&ptr);
    IL2CPP_ASSERT(paramIndex >= 0 && paramIndex < (int)paramCount);
    for (int i = 0; i < paramIndex; i++)
        ReadIndex<TypeIndex>(ptr, s_SerializedIndexSizes.typeIndex);
    return ReadIndex<TypeIndex>(ptr, s_SerializedIndexSizes.typeIndex);
}

Il2CppParameterDefinition Public_GetAOTParameterDefinition(const Il2CppMethodDefinition& method, ParameterIndex index)
{
    Il2CppParameterDefinition parameter = {};
    parameter.nameIndex = -1;
    if (method.parameterStart != -1)
    {
        parameter = GetParameterDefinitionFromIndex(NULL, method.parameterStart + index);
        parameter.token = IL2CPP_TOKEN_PARAM_DEF | (method.parameterStart + index + 1);
    }
    parameter.typeIndex = GetParameterTypeIndex(method, index);
    return parameter;
}

Il2CppMetadataMethodInfo Public_GetAOTMethodInfo(const Il2CppImage* image, Il2CppMetadataTypeHandle typeHandle, TypeMethodIndex index)
{
    const uint16_t kFlagIsUnmanagedCallersOnly = 0x8000;
    const uint16_t kFlagHasReturnParameterDef = 0x4000;

    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(typeHandle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(index >= 0 && index < typeDefinition.method_count);

    const auto* imageMetadata = GetImageMetadata(image);
    const TypeDefinitionIndex typeIndex = GetIndexForTypeDefinitionInternal(typeHandle);
    const MethodIndex methodIndex = MethodMetadataIndexFromTypeDefinitionIndex(typeDefinition, typeIndex, index);
    const Il2CppMetadataMethodDefinitionHandle handle = GetMethodDefinitionFromIndex(methodIndex);
    const Il2CppMethodDefinition methodDefinition = DeserializeMethodDefinition(handle, s_SerializedIndexSizes);
    const uint32_t token = GetMethodToken(imageMetadata, typeDefinition, typeIndex, methodIndex);

    return {
            handle,
            GetStringFromIndex(methodDefinition.nameIndex),
            il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(GetReturnTypeIndex(methodDefinition)),
            token,
            methodDefinition.flags,
            (uint16_t)(methodDefinition.iflags & ~(kFlagIsUnmanagedCallersOnly | kFlagHasReturnParameterDef)),
            methodDefinition.slot,
            GetParameterCount(methodDefinition),
            (bool)(methodDefinition.iflags & kFlagIsUnmanagedCallersOnly),
    };
}

Il2CppMetadataMethodInfo il2cpp::vm::GlobalMetadata::GetMethodInfo(const Il2CppClass* klass, TypeMethodIndex index)
{
    const uint16_t kFlagIsUnmanagedCallersOnly = 0x8000;

    IL2CPP_ASSERT(klass->typeMetadataHandle != NULL);
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle))
    {
        const Il2CppMethodDefinition& methodDefinition = *hybridclr::interop::HybridClrApi::GetMethodDefinitionFromIndex(klass->typeMetadataHandle, index);
        return {
            (Il2CppMetadataMethodDefinitionHandle)&methodDefinition,
            GetStringFromIndex(methodDefinition.nameIndex),
            GetIl2CppTypeFromIndex(methodDefinition.returnType),
            methodDefinition.token,
            methodDefinition.flags,
            (uint16_t)(methodDefinition.iflags & ~kFlagIsUnmanagedCallersOnly),
            methodDefinition.slot,
            methodDefinition.parameterCount,
            (bool)(methodDefinition.iflags & kFlagIsUnmanagedCallersOnly),
        };
    }
    return Public_GetAOTMethodInfo(klass->image, klass->typeMetadataHandle, index);
}

int il2cpp::vm::GlobalMetadata::GetVirtualMethodCount(const Il2CppClass* klass)
{
    IL2CPP_ASSERT(klass->typeMetadataHandle != NULL);
    const bool isInterpreter = hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle);
    const Il2CppTypeDefinition typeDefinition = isInterpreter
        ? *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(klass->typeMetadataHandle)
        : DeserializeTypeDefinition(klass->typeMetadataHandle, s_SerializedIndexSizes);
    const TypeDefinitionIndex typeIndex = GetIndexForTypeDefinitionInternal(klass->typeMetadataHandle);

    int virtualMethodCount = 0;

    for (uint16_t u = 0; u < typeDefinition.method_count; u++)
    {
        const Il2CppMethodDefinition methodDefinition = isInterpreter
            ? *hybridclr::interop::HybridClrApi::GetMethodDefinitionFromIndex(klass->typeMetadataHandle, u)
            : DeserializeMethodDefinition(GetMethodDefinitionFromIndex(
                MethodMetadataIndexFromTypeDefinitionIndex(typeDefinition, typeIndex, u)), s_SerializedIndexSizes);
        if (methodDefinition.flags & METHOD_ATTRIBUTE_VIRTUAL)
            virtualMethodCount++;
    }

    return virtualMethodCount;
}

Il2CppMetadataParameterInfo il2cpp::vm::GlobalMetadata::GetParameterInfo(const Il2CppClass* klass, const Il2CppMetadataMethodDefinitionHandle handle, const MethodParameterIndex paramIndex)
{
    IL2CPP_ASSERT(handle != NULL);

    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(handle))
    {
        const Il2CppParameterDefinition& parameterDefinition = *hybridclr::interop::HybridClrApi::GetParameterDefinitionFromIndex(handle, paramIndex);
        return {
            GetStringFromIndex(parameterDefinition.nameIndex),
            parameterDefinition.token,
            GetIl2CppTypeFromIndex(parameterDefinition.typeIndex),
        };
    }

    const Il2CppMethodDefinition methodDefinition = DeserializeMethodDefinition(handle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(paramIndex >= 0 && paramIndex < GetParameterCount(methodDefinition));

    const char* paramName = "";
    if (methodDefinition.parameterStart != -1)
    {
        const Il2CppParameterDefinition parameterDefinition = GetParameterDefinitionFromIndex(Type::IsArray(&klass->byval_arg) ? il2cpp_defaults.corlib : klass->image, methodDefinition.parameterStart + paramIndex);
        paramName = parameterDefinition.nameIndex == -1 ? "" : GetStringFromIndex(parameterDefinition.nameIndex);
    }

    const uint32_t token = IL2CPP_TOKEN_PARAM_DEF | (methodDefinition.parameterStart + paramIndex + 1);

    return {
            paramName,
            token,
            GetIl2CppTypeFromIndex(GetParameterTypeIndex(methodDefinition, paramIndex)),
    };
}

Il2CppMetadataPropertyInfo il2cpp::vm::GlobalMetadata::GetPropertyInfo(const Il2CppClass* klass, TypePropertyIndex index)
{
    IL2CPP_ASSERT(klass->typeMetadataHandle != NULL);
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle))
    {
        const Il2CppPropertyDefinition& property = *hybridclr::interop::HybridClrApi::GetPropertyDefinitionFromIndex(klass->typeMetadataHandle, index);
        return {
            GetStringFromIndex(property.nameIndex),
            property.get != kMethodIndexInvalid ? klass->methods[property.get] : NULL,
            property.set != kMethodIndexInvalid ? klass->methods[property.set] : NULL,
            property.attrs,
            property.token,
        };
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(klass->typeMetadataHandle, s_SerializedIndexSizes);
    IL2CPP_ASSERT(index >= 0 && index < typeDefinition.property_count);
    IL2CPP_ASSERT(typeDefinition.propertyStart != kPropertyIndexInvalid);

    const PropertyIndex globalPropertyIndex = typeDefinition.propertyStart + index;
    const Il2CppPropertyDefinition propertyDefinition = GetPropertyDefinitionFromIndex(globalPropertyIndex);

    // The property's metadata token is not stored per-property. It is reconstructed from the property's
    // position within its image's block of properties. RID is 1-based, hence the + 1.
    const auto* imageMetadata = reinterpret_cast<const Il2CppImageGlobalMetadata*>(klass->image->metadataHandle);
    const uint32_t token = IL2CPP_TOKEN_PROPERTY | (globalPropertyIndex - imageMetadata->propertyStart + 1);

    return {
            GetStringFromIndex(propertyDefinition.nameIndex),
            propertyDefinition.get != kMethodIndexInvalid ? klass->methods[propertyDefinition.get] : NULL,
            propertyDefinition.set != kMethodIndexInvalid ? klass->methods[propertyDefinition.set] : NULL,
            propertyDefinition.attrs,
            token,
    };
}

Il2CppMetadataEventInfo il2cpp::vm::GlobalMetadata::GetEventInfo(const Il2CppClass* klass, TypeEventIndex index)
{
    IL2CPP_ASSERT(klass->typeMetadataHandle != NULL);
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle))
    {
        const Il2CppEventDefinition& eventDefinition = *hybridclr::interop::HybridClrApi::GetEventDefinitionFromIndex(klass->typeMetadataHandle, index);
        return {
            GetStringFromIndex(eventDefinition.nameIndex),
            GetIl2CppTypeFromIndex(eventDefinition.typeIndex),
            eventDefinition.add != kMethodIndexInvalid ? klass->methods[eventDefinition.add] : NULL,
            eventDefinition.remove != kMethodIndexInvalid ? klass->methods[eventDefinition.remove] : NULL,
            eventDefinition.raise != kMethodIndexInvalid ? klass->methods[eventDefinition.raise] : NULL,
            eventDefinition.token,
        };
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(klass->typeMetadataHandle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(index >= 0 && index < typeDefinition.event_count);

    const EventIndex globalEventIndex = typeDefinition.eventStart + index;
    const Il2CppEventDefinition eventDefinition = GetEventDefinitionFromIndex(globalEventIndex);

    // The event's metadata token is not stored per-event. It is reconstructed from the event's position
    // within its image's block of events. RID is 1-based, hence the + 1.
    const auto* imageMetadata = reinterpret_cast<const Il2CppImageGlobalMetadata*>(klass->image->metadataHandle);
    const uint32_t token = IL2CPP_TOKEN_EVENT | (globalEventIndex - imageMetadata->eventStart + 1);

    return {
            GetStringFromIndex(eventDefinition.nameIndex),
            GetIl2CppTypeFromIndex(eventDefinition.typeIndex),
            eventDefinition.add != kMethodIndexInvalid ? klass->methods[eventDefinition.add] : NULL,
            eventDefinition.remove != kMethodIndexInvalid ? klass->methods[eventDefinition.remove] : NULL,
            eventDefinition.raise != kMethodIndexInvalid ? klass->methods[eventDefinition.raise] : NULL,
            token,
    };
}

uint32_t il2cpp::vm::GlobalMetadata::GetReturnParameterToken(Il2CppMetadataMethodDefinitionHandle handle)
{
    const uint16_t kFlagHasReturnParameterDef = 0x4000;

    IL2CPP_ASSERT(handle != NULL);
    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(handle))
    {
        const Il2CppMethodDefinition& methodDefinition = *hybridclr::interop::HybridClrApi::GetMethodDefinitionFromHandle(handle);
        return methodDefinition.returnParameterToken;
    }

    const Il2CppMethodDefinition methodDefinition = DeserializeMethodDefinition(handle, s_SerializedIndexSizes);

    if (!(methodDefinition.iflags & kFlagHasReturnParameterDef))
        return IL2CPP_TOKEN_PARAM_DEF; // nil param token (RID 0)

    // Return param is at parameterStart - 1; its token is parameterStart (1-based RID).
    return IL2CPP_TOKEN_PARAM_DEF | methodDefinition.parameterStart;
}

uint32_t il2cpp::vm::GlobalMetadata::GetParameterToken(const Il2CppClass* klass, Il2CppMetadataMethodDefinitionHandle handle, MethodParameterIndex paramIndex)
{
    IL2CPP_ASSERT(handle != NULL);
    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(handle))
        return hybridclr::interop::HybridClrApi::GetParameterDefinitionFromIndex(handle, paramIndex)->token;
    const Il2CppMethodDefinition methodDefinition = DeserializeMethodDefinition(handle, s_SerializedIndexSizes);
    return IL2CPP_TOKEN_PARAM_DEF | (methodDefinition.parameterStart + paramIndex + 1);
}

static Il2CppMetadataGenericContainerHandle GetGenericContainerFromIndex(GenericContainerIndex index)
{
    if (index == kGenericContainerIndexInvalid)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
        return hybridclr::interop::HybridClrApi::GetGenericContainerHandleFromIndex(index);

    const auto genericContainersCount = s_GlobalMetadataHeader->genericContainers.count;
    IL2CPP_ASSERT(index >= 0 && index < genericContainersCount);

    const auto serializedSize = s_GlobalMetadataHeader->genericContainers.size / genericContainersCount;
    const auto* genericContainers = reinterpret_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->genericContainers.offset;

    return reinterpret_cast<Il2CppMetadataGenericContainerHandle>(genericContainers + index * serializedSize);
}

Il2CppMetadataGenericContainerHandle Public_GetGenericContainerHandleFromIndex(GenericContainerIndex index)
{
    return GetGenericContainerFromIndex(index);
}

Il2CppGenericContainer Public_GetGenericContainerFromHandle(Il2CppMetadataGenericContainerHandle handle)
{
    IL2CPP_ASSERT(handle != NULL);
    if (Public_IsAOTMetadata(handle))
        return DeserializeGenericContainer(handle, s_SerializedIndexSizes);
    return *reinterpret_cast<const Il2CppGenericContainer*>(handle);
}

Il2CppMetadataGenericContainerHandle il2cpp::vm::GlobalMetadata::GetGenericContainerFromGenericClass(const Il2CppGenericClass* genericClass)
{
    Il2CppMetadataTypeHandle typeHandle = GetTypeHandleFromType(genericClass->type);
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(typeHandle))
    {
        const Il2CppTypeDefinition& genericType = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(typeHandle);
        return GetGenericContainerFromIndex(genericType.genericContainerIndex);
    }
    const Il2CppTypeDefinition genericType = DeserializeTypeDefinition(typeHandle, s_SerializedIndexSizes);
    return GetGenericContainerFromIndex(genericType.genericContainerIndex);
}

Il2CppMetadataGenericContainerHandle il2cpp::vm::GlobalMetadata::GetGenericContainerFromMethod(Il2CppMetadataMethodDefinitionHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(handle))
    {
        const Il2CppMethodDefinition& methodDefinition = *hybridclr::interop::HybridClrApi::GetMethodDefinitionFromHandle(handle);
        return GetGenericContainerFromIndex(methodDefinition.genericContainerIndex);
    }
    const Il2CppMethodDefinition methodDefinition = DeserializeMethodDefinition(handle, s_SerializedIndexSizes);
    return GetGenericContainerFromIndex(methodDefinition.genericContainerIndex);
}

Il2CppGenericMethod il2cpp::vm::GlobalMetadata::BuildGenericMethodFromTokenMethodTuple(const Il2CppTokenIndexMethodTuple* tuple)
{
    return BuildGenericMethodFromIndex(tuple->__genericMethodIndex);
}

static Il2CppMetadataGenericParameterHandle GetGenericParameterFromIndexInternal(GenericParameterIndex index)
{
    if (index == kGenericParameterIndexInvalid)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetGenericParameterHandleFromIndex(index);
    }

    const auto numGenericParameters = s_GlobalMetadataHeader->genericParameters.count;

    IL2CPP_ASSERT(
        index >= 0
        && index < numGenericParameters
    );
    const auto* genericParameters = (const char*)s_GlobalMetadata + s_GlobalMetadataHeader->genericParameters.offset;
    const auto serializedSize = s_GlobalMetadataHeader->genericParameters.size / numGenericParameters;
    return reinterpret_cast<Il2CppMetadataGenericParameterHandle>(genericParameters + index * serializedSize);
}

Il2CppMetadataGenericParameterHandle il2cpp::vm::GlobalMetadata::GetGenericParameterFromType(const Il2CppType* type)
{
    IL2CPP_ASSERT(type->type == IL2CPP_TYPE_VAR || type->type == IL2CPP_TYPE_MVAR);
    return type->data.genericParameterHandle;
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetContainerDeclaringType(Il2CppMetadataGenericContainerHandle handle)
{
    const Il2CppGenericContainer genericContainer = Public_GetGenericContainerFromHandle(handle);

    if (genericContainer.is_method)
        return GetMethodInfoFromMethodDefinitionIndex(genericContainer.ownerIndex)->klass;

    return GetTypeInfoFromTypeDefinitionIndex(genericContainer.ownerIndex);
}

static Il2CppGenericParameter GetGenericParameterFromHandleInternal(Il2CppMetadataGenericParameterHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterGenericParameterHandle(handle))
    {
        return *hybridclr::interop::HybridClrApi::GetGenericParameterFromHandle(handle);
    }
    return DeserializeGenericParameter(handle, s_SerializedIndexSizes);
}

Il2CppGenericParameter Public_GetGenericParameterFromHandle(Il2CppMetadataGenericParameterHandle handle)
{
    return GetGenericParameterFromHandleInternal(handle);
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetParameterDeclaringType(Il2CppMetadataGenericParameterHandle handle)
{
    // TODO: optimize this? deserialize or get from handle?
    const Il2CppGenericParameter genericParameter = GetGenericParameterFromHandleInternal(handle);

    const Il2CppMetadataGenericContainerHandle genericContainerHandle =  GetGenericContainerFromIndex(genericParameter.ownerIndex);
    const Il2CppGenericContainer genericContainer = Public_GetGenericContainerFromHandle(genericContainerHandle);

    if (genericContainer.is_method)
        return GetMethodInfoFromMethodDefinitionIndex(genericContainer.ownerIndex)->klass;

    return GetTypeInfoFromTypeDefinitionIndex(genericContainer.ownerIndex);
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetParameterDeclaringMethod(Il2CppMetadataGenericParameterHandle handle)
{
    // TODO: optimize this? deserialize or get from handle?
    const Il2CppGenericParameter genericParameter = GetGenericParameterFromHandleInternal(handle);

    const Il2CppMetadataGenericContainerHandle genericContainerHandle =  GetGenericContainerFromIndex(genericParameter.ownerIndex);
    const Il2CppGenericContainer genericContainer = Public_GetGenericContainerFromHandle(genericContainerHandle);

    if (genericContainer.is_method)
        return GetMethodInfoFromMethodDefinitionIndex(genericContainer.ownerIndex);

    return NULL;
}

Il2CppMetadataGenericParameterHandle il2cpp::vm::GlobalMetadata::GetGenericParameterFromIndex(Il2CppMetadataGenericContainerHandle handle, GenericContainerParameterIndex index)
{
    const auto genericContainer = Public_GetGenericContainerFromHandle(handle);

    IL2CPP_ASSERT(index >= 0 && index < genericContainer.type_argc);

    return GetGenericParameterFromIndexInternal(genericContainer.genericParameterStart + index);
}

const Il2CppType* il2cpp::vm::GlobalMetadata::GetGenericParameterConstraintFromIndex(Il2CppMetadataGenericParameterHandle handle, const GenericParameterConstraintIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterGenericParameterHandle(handle))
    {
        return hybridclr::interop::HybridClrApi::GetGenericParameterConstraintFromIndex(handle, index);
    }
    const Il2CppGenericParameter genericParameter = DeserializeGenericParameter(handle, s_SerializedIndexSizes);

    IL2CPP_ASSERT(index >= 0 && index < genericParameter.constraintsCount);

    const auto relativeIndex = genericParameter.constraintsStart + index;
    const auto typeIndexSize = s_SerializedIndexSizes.typeIndex;
    const auto numGenericParameterConstraints = s_GlobalMetadataHeader->genericParameterConstraints.size / typeIndexSize;

    IL2CPP_ASSERT(relativeIndex >= 0 && relativeIndex < numGenericParameterConstraints);
    const auto* constraintIndices = (const char*)s_GlobalMetadata + s_GlobalMetadataHeader->genericParameterConstraints.offset;

    return GetIl2CppTypeFromIndex(
        DeserializeIndex<TypeIndex>(constraintIndices + relativeIndex * typeIndexSize, typeIndexSize)
    );
}

static GenericParameterIndex GetIndexForGenericParameter(Il2CppMetadataGenericParameterHandle handle)
{
    IL2CPP_ASSERT(!hybridclr::interop::HybridClrApi::IsInterpreterGenericParameterHandle(handle));
    const auto numGenericParameters = s_GlobalMetadataHeader->genericParameters.count;
    const auto serializedSize = s_GlobalMetadataHeader->genericParameters.size / numGenericParameters;
    const auto* genericParameter = reinterpret_cast<const char*>(handle);
    const auto* genericParameters = (const char*)s_GlobalMetadata + s_GlobalMetadataHeader->genericParameters.offset;

    IL2CPP_ASSERT(
        genericParameter >= genericParameters
        && genericParameter < genericParameters + s_GlobalMetadataHeader->genericParameters.size
    );

    ptrdiff_t index = (genericParameter - genericParameters) / serializedSize;
    IL2CPP_ASSERT(index < numGenericParameters);
    return static_cast<GenericParameterIndex>(index);
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetGenericInstanceMethod(const MethodInfo* genericMethodDefinition, const Il2CppGenericContext* context)
{
    const MethodInfo* method = genericMethodDefinition;
    const Il2CppGenericInst* classInst = context->class_inst;
    const Il2CppGenericInst* methodInst = context->method_inst;
    if (genericMethodDefinition->is_inflated)
    {
        IL2CPP_ASSERT(genericMethodDefinition->klass->generic_class);
        classInst = GenericClass::GetInstance(genericMethodDefinition->klass->generic_class);
        method = genericMethodDefinition->genericMethod->methodDefinition;
    }

    return il2cpp::metadata::GenericMethod::GetMethod(method, classInst, methodInst);
}

const Il2CppType* il2cpp::vm::GlobalMetadata::GetTypeFromRgctxDefinition(const Il2CppRGCTXDefinition* rgctxDef)
{
    IL2CPP_ASSERT(rgctxDef->type == IL2CPP_RGCTX_DATA_TYPE || rgctxDef->type == IL2CPP_RGCTX_DATA_CLASS);
    return GetIl2CppTypeFromIndex(rgctxDef->data.__typeIndex);
}

Il2CppGenericMethod il2cpp::vm::GlobalMetadata::BuildGenericMethodFromRgctxDefinition(const Il2CppRGCTXDefinition* rgctxDef)
{
    IL2CPP_ASSERT(rgctxDef->type == IL2CPP_RGCTX_DATA_METHOD);
    return BuildGenericMethodFromIndex(rgctxDef->data.__methodIndex);
}

std::pair<const Il2CppType*, const MethodInfo*> il2cpp::vm::GlobalMetadata::GetConstrainedCallFromRgctxDefinition(const Il2CppRGCTXDefinition* rgctxTypeDef, const Il2CppRGCTXDefinition* rgctxMethodDef)
{
    IL2CPP_ASSERT(rgctxTypeDef->type == IL2CPP_RGCTX_DATA_CONSTRAINED_CALL_TYPE);
    IL2CPP_ASSERT(rgctxMethodDef->type == IL2CPP_RGCTX_DATA_CONSTRAINED_CALL_METHOD);

    const Il2CppType* type = GetIl2CppTypeFromIndex(rgctxTypeDef->data.__typeIndex);
    const MethodInfo* method = GetMethodInfoFromEncodedIndex(rgctxMethodDef->data.__encodedMethodIndex);
    return std::make_pair(type, method);
}

std::pair<const Il2CppType*, FieldIndex> il2cpp::vm::GlobalMetadata::GetFieldInfoFromRgctxDefinition(const Il2CppRGCTXDefinition* rgctxTypeDef, const Il2CppRGCTXDefinition* rgctxFieldDef)
{
    IL2CPP_ASSERT(rgctxTypeDef->type == IL2CPP_RGCTX_DATA_FIELD_OFFSET_TYPE);
    IL2CPP_ASSERT(rgctxFieldDef->type == IL2CPP_RGCTX_DATA_FIELD_OFFSET_FIELD);

    const Il2CppType* type = GetIl2CppTypeFromIndex(rgctxTypeDef->data.__typeIndex);
    return std::make_pair(type, rgctxFieldDef->data.__fieldIndex);
}

enum PackingSize
{
    Zero,
    One,
    Two,
    Four,
    Eight,
    Sixteen,
    ThirtyTwo,
    SixtyFour,
    OneHundredTwentyEight
};

static uint8_t ConvertPackingSizeEnumToValue(PackingSize packingSize)
{
    switch (packingSize)
    {
        case Zero:
            return 0;
        case One:
            return 1;
        case Two:
            return 2;
        case Four:
            return 4;
        case Eight:
            return 8;
        case Sixteen:
            return 16;
        case ThirtyTwo:
            return 32;
        case SixtyFour:
            return 64;
        case OneHundredTwentyEight:
            return 128;
        default:
            Assert(0 && "Invalid packing size!");
            return 0;
    }
}

int32_t il2cpp::vm::GlobalMetadata::StructLayoutPack(Il2CppMetadataTypeHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(handle))
    {
        const Il2CppTypeDefinition& typeDefinition = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(handle);
        return ConvertPackingSizeEnumToValue(static_cast<PackingSize>((typeDefinition.bitfield >> (kSpecifiedPackingSize - 1)) & 0xF));
    }
    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(handle, s_SerializedIndexSizes);
    return ConvertPackingSizeEnumToValue(static_cast<PackingSize>((typeDefinition.bitfield >> (kSpecifiedPackingSize - 1)) & 0xF));
}

static const Il2CppImageGlobalMetadata* GetImageMetadataForTypeDefinitionIndex(TypeDefinitionIndex index)
{
    for (int32_t imageIndex = 0; imageIndex < s_MetadataImagesCount; imageIndex++)
    {
        const Il2CppImageGlobalMetadata* imageMetadata = s_MetadataImagesTable + imageIndex;
        IL2CPP_ASSERT(index >= 0);
        if (
            index >= imageMetadata->typeStart
            && index < (imageMetadata->typeStart + static_cast<TypeDefinitionIndex>(imageMetadata->image->typeCount))
        )
            return imageMetadata;
    }

    IL2CPP_ASSERT(0 && "Failed to find owning image for type definition index");
    return NULL;
}

static const Il2CppImage* GetImageForTypeDefinitionIndex(TypeDefinitionIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
        return hybridclr::interop::HybridClrApi::GetImageForTypeDefinitionIndex(index);

    const Il2CppImageGlobalMetadata* imageMetadata = GetImageMetadataForTypeDefinitionIndex(index);
    return imageMetadata != NULL ? imageMetadata->image : NULL;
}

Il2CppMetadataTypeHandle GetTypeHandle(TypeDefinitionIndex index)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetTypeHandleFromIndex(index);
    }
    const auto numTypeDefinitions = s_GlobalMetadataHeader->typeDefinitions.count;
    IL2CPP_ASSERT(index >= 0 && index < numTypeDefinitions);
    const auto typeDefinitionSize = s_GlobalMetadataHeader->typeDefinitions.size / numTypeDefinitions;
    const auto* typeDefinitions = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->typeDefinitions.offset;
    return reinterpret_cast<const Il2CppMetadataTypeHandle>(typeDefinitions + index * typeDefinitionSize);
}

static Il2CppClass* FromTypeDefinition(TypeDefinitionIndex index)
{
    const auto typeHandle = GetTypeHandle(index);
    Il2CppTypeDefinition typeDefinition;
    const Il2CppTypeDefinitionSizes* typeDefinitionSizes;
    if (hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(typeHandle))
    {
        typeDefinition = *hybridclr::interop::HybridClrApi::GetTypeDefinitionFromTypeHandle(typeHandle);
        typeDefinitionSizes = hybridclr::interop::HybridClrApi::GetTypeDefinitionSizesFromHandle(typeHandle);
    }
    else
    {
        typeDefinition = DeserializeTypeDefinition(typeHandle, s_SerializedIndexSizes);
        typeDefinitionSizes = s_Il2CppMetadataRegistration->typeDefinitionsSizes[index];
    }
    const Il2CppImage* image = GetImageForTypeDefinitionIndex(index);
    Il2CppClass* typeInfo = (Il2CppClass*)IL2CPP_CALLOC(1, sizeof(Il2CppClass) + (sizeof(VirtualInvokeData) * typeDefinition.vtable_count));
    typeInfo->klass = typeInfo;
    typeInfo->image = image;
    typeInfo->name = GetStringFromIndex(typeDefinition.nameIndex);
    typeInfo->namespaze = GetStringFromIndex(typeDefinition.namespaceIndex);
    typeInfo->byval_arg = *il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(typeDefinition.byvalTypeIndex);
    typeInfo->this_arg = typeInfo->byval_arg;
    typeInfo->this_arg.byref = true;
    typeInfo->this_arg.valuetype = 0;
    typeInfo->typeMetadataHandle = typeHandle;
    typeInfo->genericContainerHandle = GetGenericContainerFromIndex(typeDefinition.genericContainerIndex);
    typeInfo->instance_size = typeDefinitionSizes->instance_size;
    typeInfo->actualSize = typeDefinitionSizes->instance_size;     // actualySize is instance_size for compiler generated values
    typeInfo->native_size = typeDefinitionSizes->native_size;
    typeInfo->static_fields_size = typeDefinitionSizes->static_fields_size;
    typeInfo->thread_static_fields_size = typeDefinitionSizes->thread_static_fields_size;
    typeInfo->thread_static_fields_offset = -1;
    typeInfo->flags = typeDefinition.flags;
    typeInfo->enumtype = (typeDefinition.bitfield >> (kBitIsEnum - 1)) & 0x1;
    typeInfo->is_generic = typeDefinition.genericContainerIndex != kGenericContainerIndexInvalid;     // generic if we have a generic container
    typeInfo->has_finalize = (typeDefinition.bitfield >> (kBitHasFinalizer - 1)) & 0x1;
    typeInfo->has_idynamic_interface_castable = (typeDefinition.bitfield >> (kBitHasIDynamicInterfaceCastable - 1)) & 0x1;
    typeInfo->cctor_finished_or_no_cctor = ((typeDefinition.bitfield >> (kBitHasStaticConstructor - 1)) & 0x1) == 0;
    typeInfo->is_blittable = (typeDefinition.bitfield >> (kBitIsBlittable - 1)) & 0x1;
    typeInfo->is_import_or_windows_runtime = (typeDefinition.bitfield >> (kBitIsImportOrWindowsRuntime - 1)) & 0x1;
    typeInfo->packingSize = ConvertPackingSizeEnumToValue(static_cast<PackingSize>((typeDefinition.bitfield >> (kPackingSize - 1)) & 0xF));
    typeInfo->is_byref_like = (typeDefinition.bitfield >> (kBitIsByRefLike - 1)) & 0x1;
    typeInfo->has_inline_array = (typeDefinition.bitfield >> (kBitHasInlineArray - 1)) & 0x1;
    typeInfo->method_count = typeDefinition.method_count;
    typeInfo->property_count = typeDefinition.property_count;
    typeInfo->field_count = typeDefinition.field_count;
    typeInfo->event_count = typeDefinition.event_count;
    typeInfo->nested_type_count = typeDefinition.nested_type_count;
    typeInfo->vtable_count = typeDefinition.vtable_count;
    typeInfo->interfaces_count = typeDefinition.interfaces_count;
    typeInfo->interface_offsets_count = typeDefinition.interface_offsets_count;
    // The type's metadata token is not stored per-type. It is reconstructed from the type's position
    // within its image's contiguous, RID-ordered block of type definitions (see TypeDefinitionsWriter /
    // MetadataCollector.AddTypeInfos). RID is 1-based, hence the + 1.
    typeInfo->token = hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(typeHandle)
        ? typeDefinition.token
        : IL2CPP_TOKEN_TYPE_DEF | (index - GetImageMetadata(image)->typeStart + 1);
    typeInfo->interopData = il2cpp::vm::MetadataCache::GetInteropDataForType(&typeInfo->byval_arg);

    if (typeDefinition.parentIndex != kTypeIndexInvalid)
        typeInfo->parent = il2cpp::vm::Class::FromIl2CppType(il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(typeDefinition.parentIndex));

    if (typeDefinition.declaringTypeIndex != kTypeIndexInvalid)
        typeInfo->declaringType = il2cpp::vm::Class::FromIl2CppType(il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(typeDefinition.declaringTypeIndex));

    typeInfo->castClass = typeInfo->element_class = typeInfo;
    if (typeInfo->enumtype)
    {
        typeInfo->castClass = typeInfo->element_class = il2cpp::vm::Class::FromIl2CppType(il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(typeDefinition.parentIndex));
        typeInfo->parent = il2cpp_defaults.enum_class;
    }

    il2cpp::vm::Class::SetDebugName(typeInfo);

    return typeInfo;
}

Il2CppClass* Public_CreateTypeInfoFromTypeDefinitionIndex(TypeDefinitionIndex index)
{
    return FromTypeDefinition(index);
}

const Il2CppType* il2cpp::vm::GlobalMetadata::GetIl2CppTypeFromIndex(TypeIndex index)
{
    if (index == kTypeIndexInvalid)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetIl2CppTypeFromIndex(index);
    }

    IL2CPP_ASSERT(index < s_Il2CppMetadataRegistration->typesCount && "Invalid type index ");

    return s_Il2CppMetadataRegistration->types[index];
}

uint16_t il2cpp::vm::GlobalMetadata::GetGenericContainerCount(Il2CppMetadataGenericContainerHandle handle)
{
    if (handle == NULL)
        return 0;

    const Il2CppGenericContainer container = Public_GetGenericContainerFromHandle(handle);
    return container.type_argc;
}

void il2cpp::vm::GlobalMetadata::MakeGenericArgType(Il2CppMetadataGenericContainerHandle containerHandle, Il2CppMetadataGenericParameterHandle paramHandle, Il2CppType* arg)
{
    const Il2CppGenericContainer container = Public_GetGenericContainerFromHandle(containerHandle);

    arg->type = container.is_method ? IL2CPP_TYPE_MVAR : IL2CPP_TYPE_VAR;
    arg->data.genericParameterHandle = paramHandle;
}

bool il2cpp::vm::GlobalMetadata::GetGenericContainerIsMethod(Il2CppMetadataGenericContainerHandle handle)
{
    if (handle == NULL)
        return false;

    const Il2CppGenericContainer container = Public_GetGenericContainerFromHandle(handle);
    return container.is_method;
}

int16_t il2cpp::vm::GlobalMetadata::GetGenericConstraintCount(Il2CppMetadataGenericParameterHandle handle)
{
    const Il2CppGenericParameter genericParameter = GetGenericParameterFromHandleInternal(handle);
    return genericParameter.constraintsCount;
}

const char* il2cpp::vm::GlobalMetadata::GetGenericParameterName(Il2CppMetadataGenericParameterHandle handle)
{
    const Il2CppGenericParameter genericParameter = GetGenericParameterFromHandleInternal(handle);
    return GetStringFromIndex(genericParameter.nameIndex);
}

Il2CppGenericParameterInfo il2cpp::vm::GlobalMetadata::GetGenericParameterInfo(Il2CppMetadataGenericParameterHandle handle)
{
    const Il2CppGenericParameter genericParameter = GetGenericParameterFromHandleInternal(handle);

    return {
            GetGenericContainerFromIndex(genericParameter.ownerIndex),
            GetStringFromIndex(genericParameter.nameIndex),
            genericParameter.num,
            genericParameter.flags
    };
}

uint16_t il2cpp::vm::GlobalMetadata::GetGenericParameterFlags(Il2CppMetadataGenericParameterHandle handle)
{
    const Il2CppGenericParameter genericParameter = GetGenericParameterFromHandleInternal(handle);
    return genericParameter.flags;
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetMethodInfoFromCatchPoint(const Il2CppCatchPoint* cp)
{
    return GetMethodInfoFromMethodDefinitionIndex(cp->__methodDefinitionIndex);
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetMethodInfoFromSequencePoint(const Il2CppSequencePoint* seqPoint)
{
    return GetMethodInfoFromMethodDefinitionIndex(seqPoint->__methodDefinitionIndex);
}

// Returns the global method definition index for a non-inflated MethodInfo*, or -1 on failure.
// This is the same value the IL2CPP codegen writes into Il2CppSequencePoint::__methodDefinitionIndex.
#if IL2CPP_CODE_COVERAGE
MethodIndex il2cpp::vm::GlobalMetadata::GetMethodDefinitionIndex(const MethodInfo* method)
{
    if (method->is_inflated)
        return -1;

    const Il2CppClass* klass = method->klass;
    if (klass == NULL || klass->typeMetadataHandle == NULL || klass->methods == NULL ||
        hybridclr::interop::HybridClrApi::IsInterpreterTypeHandle(klass->typeMetadataHandle))
        return -1;

    MethodIndex localIndex = -1;
    for (int32_t i = 0; i < klass->method_count; i++)
    {
        if (klass->methods[i] == method)
        {
            localIndex = i;
            break;
        }
    }
    if (localIndex < 0)
        return -1;

    const Il2CppTypeDefinition typeDefinition = DeserializeTypeDefinition(klass->typeMetadataHandle, s_SerializedIndexSizes);
    const TypeDefinitionIndex typeIndex = GetIndexForTypeDefinitionInternal(klass->typeMetadataHandle);
    return MethodMetadataIndexFromTypeDefinitionIndex(typeDefinition, typeIndex, localIndex);
}

bool il2cpp::vm::GlobalMetadata::IsValidCodeCoverageSequencePoint(const Il2CppSequencePoint* sp)
{
    // A sequence point counts toward coverage only if it's a normal point (not a step-out marker)
    // with a real IL offset (entry/exit markers use out-of-range sentinel offsets).
    return sp->kind == kSequencePointKind_Normal && sp->ilOffset >= 0 && sp->ilOffset < 0xFFFFFF;
}

const Il2CppSequencePoint* il2cpp::vm::GlobalMetadata::FindFirstSequencePoint(const MethodInfo* method)
{
    if (method == nullptr)
        return nullptr;

    // Sequence points live with the method's *definition* (a generic instantiation shares them).
    const MethodInfo* defMethod = (method->is_inflated && method->genericMethod != nullptr && method->genericMethod->methodDefinition != nullptr)
        ? method->genericMethod->methodDefinition
        : method;

    const MethodIndex defIndex = GetMethodDefinitionIndex(defMethod);
    if (defIndex < 0)
        return nullptr;

    const Il2CppClass* klass = defMethod->klass;
    if (klass == nullptr || klass->image == nullptr || klass->image->codeGenModule == nullptr)
        return nullptr;

    const Il2CppDebuggerMetadataRegistration* dm = klass->image->codeGenModule->debuggerMetadata;
    if (dm == nullptr || dm->numSequencePoints <= 0)
        return nullptr;

    // A method's sequence points are contiguous within its module, and the blocks are ordered by
    // __methodDefinitionIndex (collection walks types/methods in definition order with no later sort),
    // so a lower_bound binary search locates the start of this method's block.
    int32_t lo = 0;
    int32_t hi = dm->numSequencePoints;
    while (lo < hi)
    {
        int32_t mid = lo + (hi - lo) / 2;
        if (dm->sequencePoints[mid].__methodDefinitionIndex < defIndex)
            lo = mid + 1;
        else
            hi = mid;
    }

    if (lo >= dm->numSequencePoints || dm->sequencePoints[lo].__methodDefinitionIndex != defIndex)
        return nullptr;

    // Guard the (emergent, unenforced) "sorted by method definition index" invariant the binary search
    // relies on: in a sorted array the SP before this block must belong to an earlier method.
    IL2CPP_ASSERT(lo == 0 || dm->sequencePoints[lo - 1].__methodDefinitionIndex < defIndex);

    return &dm->sequencePoints[lo];
}

// Locates the method's contiguous sequence-point block: returns its first SP (the pointer cached on
// the MethodInfo at entry, or located by binary search for a method whose coverage hasn't been
// allocated yet) and, via dmOut, the owning module's debugger metadata (needed for the block's end
// bound and the source-file table).
static const Il2CppSequencePoint* GetMethodSequencePointBlock(const MethodInfo* method, const Il2CppDebuggerMetadataRegistration** dmOut)
{
    *dmOut = nullptr;
    if (method == nullptr)
        return nullptr;

    // Sequence points live with the method's *definition* and are contiguous within that module.
    const MethodInfo* defMethod = (method->is_inflated && method->genericMethod != nullptr && method->genericMethod->methodDefinition != nullptr)
        ? method->genericMethod->methodDefinition
        : method;

    const Il2CppClass* klass = defMethod->klass;
    if (klass == nullptr || klass->image == nullptr || klass->image->codeGenModule == nullptr)
        return nullptr;

    const Il2CppDebuggerMetadataRegistration* dm = klass->image->codeGenModule->debuggerMetadata;
    if (dm == nullptr || dm->numSequencePoints <= 0)
        return nullptr;

    const Il2CppSequencePoint* first = method->sequencePoints;
    if (first == nullptr)
    {
        // The method hasn't run, so method entry never cached anything. Locate its block and cache the
        // first-SP pointer together with the normal-SP count, so this and later reads are plain field
        // accesses. (sequencePointHits stays null, so reported hit counts are correctly 0.)
        first = il2cpp::vm::GlobalMetadata::FindFirstSequencePoint(method);
        if (first == nullptr)
            return nullptr;

        const MethodIndex defIndex = first->__methodDefinitionIndex;
        const Il2CppSequencePoint* blockEnd = dm->sequencePoints + dm->numSequencePoints;
        int32_t count = 0;
        for (const Il2CppSequencePoint* sp = first; sp < blockEnd && sp->__methodDefinitionIndex == defIndex; ++sp)
        {
            if (il2cpp::vm::GlobalMetadata::IsValidCodeCoverageSequencePoint(sp))
                count++;
        }

        il2cpp::os::FastAutoLock lock(&il2cpp::vm::g_MetadataLock);
        if (method->sequencePoints == nullptr)
        {
            const_cast<MethodInfo*>(method)->sequencePointCount = count;
            const_cast<MethodInfo*>(method)->sequencePoints = first; // published last
        }
    }

    *dmOut = dm;
    return first;
}

int32_t il2cpp::vm::GlobalMetadata::GetSequencePointCount(const MethodInfo* method)
{
    if (method->sequencePointCount > 0)
        return method->sequencePointCount;

    // Locating the block caches sequencePointCount on the MethodInfo (for a method that hasn't run),
    // so the count is a plain field read here and on subsequent calls.
    const Il2CppDebuggerMetadataRegistration* dm = nullptr;
    GetMethodSequencePointBlock(method, &dm);
    return method->sequencePointCount;
}

#endif // IL2CPP_CODE_COVERAGE

void il2cpp::vm::GlobalMetadata::WalkInitializedMethods(MethodWalkCallback callback, void* context)
{
    // s_MethodInfoDefinitionTable entries are populated lazily under g_MetadataLock
    // (GetMethodInfoFromMethodDefinitionIndex). Hold that lock while iterating so we never observe a
    // half-published entry. s_GlobalMetadataHeader itself is immutable after Initialize.
    il2cpp::os::FastAutoLock lock(&il2cpp::vm::g_MetadataLock);
    int32_t methodCount = s_GlobalMetadataHeader->methods.count;
    for (int32_t i = 0; i < methodCount; i++)
    {
        const MethodInfo* method = s_MethodInfoDefinitionTable[i];
        if (method != nullptr)
            callback(method, context);
    }
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetTypeInfoFromTypeSourcePair(const Il2CppTypeSourceFilePair* pair)
{
    return GetTypeInfoFromTypeDefinitionIndex(pair->__klassIndex);
}

Il2CppClass* il2cpp::vm::GlobalMetadata::GetTypeInfoFromTypeIndex(TypeIndex index, bool throwOnError)
{
    if (index == kTypeIndexInvalid)
        return NULL;

    if (hybridclr::interop::HybridClrApi::IsInterpreterIndex(index))
    {
        return hybridclr::interop::HybridClrApi::GetTypeInfoFromTypeIndex(index, throwOnError);
    }

    IL2CPP_ASSERT(index < s_Il2CppMetadataRegistration->typesCount && "Invalid type index ");

    return utils::InitOnce(&s_TypeInfoTable[index], &g_MetadataLock, [index, throwOnError](il2cpp::os::FastAutoLock& _)
    {
        const Il2CppType* type = s_Il2CppMetadataRegistration->types[index];

        Il2CppClass *klass = Class::FromIl2CppType(type, throwOnError);
        if (klass != NULL)
        {
            if (throwOnError)
                return ClassInlines::InitFromCodegenSlow(klass);

            Class::Init(klass);
            if (klass->initializationExceptionGCHandle)
                return (Il2CppClass*)NULL;
        }
        return klass;
    });
}

const MethodInfo* il2cpp::vm::GlobalMetadata::GetMethodInfoFromMethodHandle(Il2CppMetadataMethodDefinitionHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(handle))
    {
        return hybridclr::interop::HybridClrApi::GetMethodInfoFromMethodHandle(handle);
    }
    const auto* methods = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methods.offset;
    const auto* method = reinterpret_cast<const char*>(handle);
    const auto numMethods = s_GlobalMetadataHeader->methods.count;
    const auto serializedSize = s_GlobalMetadataHeader->methods.size / numMethods;

    const MethodIndex index = static_cast<MethodIndex>((method - methods) / serializedSize);

    IL2CPP_ASSERT(index >= 0 && index < numMethods);

    return GetMethodInfoFromMethodDefinitionIndex(index);
}

MethodIndex Public_GetMethodIndexFromMethodHandle(Il2CppMetadataMethodDefinitionHandle handle)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterMethodHandle(handle))
    {
        return hybridclr::interop::HybridClrApi::GetMethodIndexFromMethodHandle(handle);
    }
    const auto* methods = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methods.offset;
    const auto* method = reinterpret_cast<const char*>(handle);
    const auto numMethods = s_GlobalMetadataHeader->methods.count;
    const auto serializedSize = s_GlobalMetadataHeader->methods.size / numMethods;

    return static_cast<MethodIndex>((method - methods) / serializedSize);
}

#if IL2CPP_ENABLE_NATIVE_STACKTRACES
namespace
{
    // The method spec tables are split by category; their indices form three contiguous
    // ranges. The method definition index is the first field of every category struct.
    MethodIndex GetMethodDefinitionIndexFromGenericMethodIndex(GenericMethodIndex index)
    {
        IL2CPP_ASSERT(index >= 0);
        const int32_t onGenericTypeCount = s_GlobalMetadataHeader->methodSpecsOnGenericType.count;
        const int32_t genericOnTypeCount = s_GlobalMetadataHeader->genericMethodSpecsOnType.count;

        if (index < onGenericTypeCount)
        {
            const auto stride = s_GlobalMetadataHeader->methodSpecsOnGenericType.size / onGenericTypeCount;
            const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methodSpecsOnGenericType.offset;
            return DeserializeMethodSpecOnGenericType(base + index * stride, s_SerializedIndexSizes).methodDefinitionIndex;
        }
        if (index < onGenericTypeCount + genericOnTypeCount)
        {
            const auto localIndex = index - onGenericTypeCount;
            const auto stride = s_GlobalMetadataHeader->genericMethodSpecsOnType.size / genericOnTypeCount;
            const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->genericMethodSpecsOnType.offset;
            return DeserializeGenericMethodSpecOnType(base + localIndex * stride, s_SerializedIndexSizes).methodDefinitionIndex;
        }
        const auto localIndex = index - onGenericTypeCount - genericOnTypeCount;
        IL2CPP_ASSERT(localIndex < s_GlobalMetadataHeader->methodSpecs.count);
        const auto stride = s_GlobalMetadataHeader->methodSpecs.size / s_GlobalMetadataHeader->methodSpecs.count;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->methodSpecs.offset;
        return DeserializeMethodSpec(base + localIndex * stride, s_SerializedIndexSizes).methodDefinitionIndex;
    }
}

void il2cpp::vm::GlobalMetadata::GetAllManagedMethods(std::vector<MethodDefinitionKey>& managedMethods)
{
    const size_t methodDefinitionsCount = s_GlobalMetadataHeader->methods.count;
    const int32_t genericMethodTableTotalCount = s_GlobalMetadataHeader->genericMethodFunctionsDefinitions.count
        + s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.count;
    managedMethods.reserve(methodDefinitionsCount + genericMethodTableTotalCount);

    for (int32_t i = 0; i < s_MetadataImagesCount; i++)
    {
        const Il2CppImageGlobalMetadata* image = s_MetadataImagesTable + i;

        for (size_t j = 0; j < image->image->typeCount; j++)
        {
            const TypeDefinitionIndex typeIndex = image->typeStart + static_cast<int32_t>(j);
            const Il2CppTypeDefinition type = DeserializeTypeDefinition(GetTypeHandle(typeIndex), s_SerializedIndexSizes);

            for (uint16_t u = 0; u < type.method_count; u++)
            {
                const MethodIndex globalIndex = MethodMetadataIndexFromTypeDefinitionIndex(type, typeIndex, u);
                const Il2CppMetadataMethodDefinitionHandle handle = GetMethodDefinitionFromIndex(globalIndex);
                const uint32_t token = GetMethodToken(image, type, typeIndex, globalIndex);
                MethodDefinitionKey methodKey;
                methodKey.methodHandle = handle;
                methodKey.method = il2cpp::vm::MetadataCache::GetMethodPointer(image->image, token);
                if (methodKey.method)
                    managedMethods.push_back(methodKey);
            }
        }
    }

    const int32_t noAdjustorCount = s_GlobalMetadataHeader->genericMethodFunctionsDefinitions.count;
    if (noAdjustorCount > 0)
    {
        const auto stride = s_GlobalMetadataHeader->genericMethodFunctionsDefinitions.size / noAdjustorCount;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->genericMethodFunctionsDefinitions.offset;
        for (int32_t i = 0; i < noAdjustorCount; i++)
        {
            const Il2CppGenericMethodFunctionsDefinitions entry = DeserializeGenericMethodFunctionsDefinitions(base + i * stride, s_SerializedIndexSizes);
            MethodDefinitionKey methodKey;
            methodKey.methodHandle = GetMethodDefinitionFromIndex(GetMethodDefinitionIndexFromGenericMethodIndex(entry.genericMethodIndex));
            IL2CPP_ASSERT(entry.methodIndex < static_cast<int32_t>(s_GlobalMetadata_CodeRegistration->genericMethodPointersCount));
            methodKey.method = s_GlobalMetadata_CodeRegistration->genericMethodPointers[entry.methodIndex];
            managedMethods.push_back(methodKey);
        }
    }

    const int32_t withAdjustorCount = s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.count;
    if (withAdjustorCount > 0)
    {
        const auto stride = s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.size / withAdjustorCount;
        const auto* base = static_cast<const char*>(s_GlobalMetadata) + s_GlobalMetadataHeader->genericMethodFunctionsDefinitionsWithAdjustor.offset;
        for (int32_t i = 0; i < withAdjustorCount; i++)
        {
            const Il2CppGenericMethodFunctionsDefinitionsWithAdjustor entry = DeserializeGenericMethodFunctionsDefinitionsWithAdjustor(base + i * stride, s_SerializedIndexSizes);
            MethodDefinitionKey methodKey;
            methodKey.methodHandle = GetMethodDefinitionFromIndex(GetMethodDefinitionIndexFromGenericMethodIndex(entry.genericMethodIndex));
            IL2CPP_ASSERT(entry.methodIndex < static_cast<int32_t>(s_GlobalMetadata_CodeRegistration->genericMethodPointersCount));
            methodKey.method = s_GlobalMetadata_CodeRegistration->genericMethodPointers[entry.methodIndex];
            managedMethods.push_back(methodKey);
        }
    }
}

#endif

int32_t il2cpp::vm::GlobalMetadata::GetInvokerTableIndexForMethod(const Il2CppImage* image, uint32_t rid)
{
    const auto& header = *s_GlobalMetadataHeader;
    if (header.invokerIndices.count == 0)
        return kMethodIndexInvalid;

    const auto stride = header.invokerIndices.size / header.invokerIndices.count;
    const auto* base = static_cast<const char*>(s_GlobalMetadata) + header.invokerIndices.offset;
    const auto* metadataImage = reinterpret_cast<const Il2CppImageGlobalMetadata*>(image->metadataHandle);
    const char* ptr = base + (metadataImage->invokerIndicesStart + static_cast<int32_t>(rid) - 1) * stride;
    return DeserializeIndex<int32_t>(ptr, stride);
}

static int CompareTokenRangePairByToken(const void* pkey, const void* pelem)
{
    return (int)(((Il2CppTokenRangePair*)pkey)->token - ((Il2CppTokenRangePair*)pelem)->token);
}

il2cpp::vm::RGCTXCollection il2cpp::vm::GlobalMetadata::GetRGCTXItems(const Il2CppImage* image, uint32_t token)
{
    const auto* metadataImage = reinterpret_cast<const Il2CppImageGlobalMetadata*>(image->metadataHandle);
    if (metadataImage->rgctxRangesCount == 0)
        return RGCTXCollection();

    const auto& header = *s_GlobalMetadataHeader;
    const auto* rangesBase = reinterpret_cast<const Il2CppTokenRangePair*>(static_cast<const char*>(s_GlobalMetadata) + header.rgctxRanges.offset);
    const Il2CppTokenRangePair* imageRanges = rangesBase + metadataImage->rgctxRangesStart;

    Il2CppTokenRangePair key;
    memset(&key, 0, sizeof(key));
    key.token = token;

    const Il2CppTokenRangePair* res = (const Il2CppTokenRangePair*)bsearch(
        &key, imageRanges, metadataImage->rgctxRangesCount, sizeof(Il2CppTokenRangePair), CompareTokenRangePairByToken);

    if (res == NULL)
        return RGCTXCollection();

    const char* valuesBase = static_cast<const char*>(s_GlobalMetadata) + header.rgctxValues.offset;
    return RGCTXCollection(valuesBase + (int64_t)res->range.start * RGCTXCollection::kStride, res->range.length);
}

uint32_t il2cpp::vm::GlobalMetadata::GetImageStaticConstructorCount(const Il2CppImage* image)
{
    if (hybridclr::interop::HybridClrApi::IsInterpreterImage(image))
        return 0;
    return GetImageMetadata(image)->staticConstructorCount;
}

TypeDefinitionIndex il2cpp::vm::GlobalMetadata::GetStaticConstructorTypeIndex(const Il2CppImage* image, uint32_t index)
{
    const auto& header = *s_GlobalMetadataHeader;
    const auto stride = header.staticConstructorTypeIndices.size / header.staticConstructorTypeIndices.count;
    const auto* base = static_cast<const char*>(s_GlobalMetadata) + header.staticConstructorTypeIndices.offset;
    const auto* metadataImage = reinterpret_cast<const Il2CppImageGlobalMetadata*>(image->metadataHandle);
    const char* ptr = base + (metadataImage->staticConstructorStart + static_cast<int32_t>(index)) * stride;
    return DeserializeIndex<TypeDefinitionIndex>(ptr, stride);
}
