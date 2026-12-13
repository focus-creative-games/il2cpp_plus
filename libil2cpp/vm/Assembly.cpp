#include "il2cpp-config.h"
#include "vm/Assembly.h"
#include "vm/AssemblyName.h"
#include "vm/MetadataCache.h"
#include "vm/Runtime.h"
#include "vm-utils/VmStringUtils.h"
#include "il2cpp-tabledefs.h"
#include "il2cpp-class-internals.h"
#include "utils/Il2CppHashMap.h"
#include "hybridclr/interop/HybridClrApi.h"

#include <vector>
#include <string>

namespace il2cpp
{
namespace vm
{
    static baselib::ReentrantLock s_assemblyLock;
    // copy on write
    static int32_t s_assemblyVersion = 1;
    static AssemblyVector s_Assemblies;

    static int32_t s_snapshotAssemblyVersion = 0;
    static AssemblyVector* s_snapshotAssemblies = nullptr;
    static Il2CppHashMap<const char*, Il2CppAssembly*, hybridclr::utils::CStringHash, hybridclr::utils::CStringEqualTo> s_snapshotAssemblyMap;

    static void CopyValidAssemblies(AssemblyVector& dst, const AssemblyVector& src)
    {
        for (AssemblyVector::const_iterator assIt = src.begin(); assIt != src.end(); ++assIt)
        {
            const Il2CppAssembly* ass = *assIt;
            if (ass->token)
            {
                dst.push_back(ass);
            }
        }
    }

    static void RebuildAssemblySnapshotLocked()
    {
        // FIXME: memory leak
        s_snapshotAssemblies = new AssemblyVector();
        CopyValidAssemblies(*s_snapshotAssemblies, s_Assemblies);
        s_snapshotAssemblyMap.clear();
        for (AssemblyVector::const_iterator it = s_snapshotAssemblies->begin(); it != s_snapshotAssemblies->end(); ++it)
        {
            const Il2CppAssembly* ass = *it;
            s_snapshotAssemblyMap[ass->image->nameNoExt] = const_cast<Il2CppAssembly*>(ass);
        }
        s_snapshotAssemblyVersion = s_assemblyVersion;
    }

    AssemblyVector* Assembly::GetAllAssemblies()
    {
        os::FastAutoLock lock(&s_assemblyLock);
        if (s_assemblyVersion != s_snapshotAssemblyVersion)
        {
            RebuildAssemblySnapshotLocked();
        }

        return s_snapshotAssemblies;
    }


    void Public_GetAllAssemblies(AssemblyVector& assemblies)
    {
        os::FastAutoLock lock(&s_assemblyLock);
        if (s_assemblyVersion != s_snapshotAssemblyVersion)
        {
            CopyValidAssemblies(assemblies, s_Assemblies);
        }
        else
        {
            assemblies = *s_snapshotAssemblies;
        }
    }

    Il2CppAssembly* Public_FindAssemblyByName(const char* assemblyName)
    {
        os::FastAutoLock lock(&s_assemblyLock);
        if (s_assemblyVersion != s_snapshotAssemblyVersion)
        {
            RebuildAssemblySnapshotLocked();
        }

        Il2CppHashMap<const char*, Il2CppAssembly*, hybridclr::utils::CStringHash, hybridclr::utils::CStringEqualTo>::iterator it =
            s_snapshotAssemblyMap.find(assemblyName);
        if (it != s_snapshotAssemblyMap.end())
            return it->second;
        return NULL;
    }

    const Il2CppAssembly* Assembly::GetLoadedAssembly(const char* name)
    {
        os::FastAutoLock lock(&s_assemblyLock);
        for (AssemblyVector::const_iterator assembly = s_Assemblies.begin(); assembly != s_Assemblies.end(); ++assembly)
        {
            if (strcmp((*assembly)->aname.name, name) == 0)
                return *assembly;
        }

        return NULL;
    }

    Il2CppImage* Assembly::GetImage(const Il2CppAssembly* assembly)
    {
        return assembly->image;
    }

    void Assembly::GetReferencedAssemblies(const Il2CppAssembly* assembly, AssemblyNameVector* target)
    {
        for (int32_t sourceIndex = 0; sourceIndex < assembly->referencedAssemblyCount; sourceIndex++)
        {
            const Il2CppAssembly* refAssembly = MetadataCache::GetReferencedAssembly(assembly, sourceIndex);

            target->push_back(&refAssembly->aname);
        }
    }

    static bool ends_with(const char *str, const char *suffix)
    {
        if (!str || !suffix)
            return false;

        const size_t lenstr = strlen(str);
        const size_t lensuffix = strlen(suffix);
        if (lensuffix >  lenstr)
            return false;

        return strncmp(str + lenstr - lensuffix, suffix, lensuffix) == 0;
    }

    const Il2CppAssembly* Assembly::Load(const char* name)
    {
        os::FastAutoLock lock(&s_assemblyLock);
        
        const size_t len = strlen(name);
        utils::VmStringUtils::CaseInsensitiveComparer comparer;

        for (AssemblyVector::const_iterator assembly = s_Assemblies.begin(); assembly != s_Assemblies.end(); ++assembly)
        {
            if (comparer(name, (*assembly)->aname.name))
                return *assembly;
        }

        if (!ends_with(name, ".dll") && !ends_with(name, ".exe"))
        {
            char *tmp = new char[len + 5];

            memset(tmp, 0, len + 5);

            memcpy(tmp, name, len);
            memcpy(tmp + len, ".dll", 4);

            const Il2CppAssembly* result = Load(tmp);

            if (!result)
            {
                memcpy(tmp + len, ".exe", 4);
                result = Load(tmp);
            }

            delete[] tmp;

            return result;
        }
        else
        {
            for (AssemblyVector::const_iterator assembly = s_Assemblies.begin(); assembly != s_Assemblies.end(); ++assembly)
            {
                if (comparer(name, (*assembly)->image->name))
                    return *assembly;
            }

            return NULL;
        }
    }

    void Assembly::Register(const Il2CppAssembly* assembly)
    {
        // register at il2cpp::init, so it doesn't need to be locked
        s_Assemblies.push_back(assembly);
        ++s_assemblyVersion;
    }

    void Public_RegisterInterpreterAssembly(const Il2CppAssembly* assembly)
    {
        os::FastAutoLock lock(&s_assemblyLock);
        ++s_assemblyVersion;

        // place holder assemblies may be registered multiple times
        for (AssemblyVector::const_iterator it = s_Assemblies.begin(); it != s_Assemblies.end(); ++it)
        {
            if (*it == assembly)
                return;
        }
        s_Assemblies.push_back(assembly);
    }

    void Public_InvalidateAssemblyList()
    {
        os::FastAutoLock lock(&s_assemblyLock);
        ++s_assemblyVersion;
    }

    void Assembly::ClearAllAssemblies()
    {
        os::FastAutoLock lock(&s_assemblyLock);
        s_Assemblies.clear();
    }

    void Assembly::Initialize()
    {
    }
} /* namespace vm */
} /* namespace il2cpp */
