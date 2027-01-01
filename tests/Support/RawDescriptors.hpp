#pragma once

// Descriptors installed at chosen component ids without minting a TypeID. A test
// that needs an id the shared test types do not have (a high id, a gap, a fixed
// order) installs one of these instead of declaring a new type, so the binary's
// process-wide id assignment is left alone.

#include <cstddef>
#include <initializer_list>
#include <Astra/Component/ComponentRegistry.hpp>
#include <Astra/Core/TypeContext.hpp>
#include "../TestComponents.hpp"

namespace Astra::TestSupport
{
    // A Position-shaped descriptor at a chosen id, with a hash no real type has.
    inline Astra::ComponentDescriptor RawDescriptor(Astra::ComponentID id, const char* name = "raw")
    {
        Astra::ComponentDescriptor d = Astra::ComponentRegistry::MakeDescriptor<Astra::Test::Position>(id, nullptr);
        d.id = id;
        d.hash = 0xC01D'0000'0000'0000ull + id;
        d.name = name;
        return d;
    }

    // Installs RawDescriptor(id) for each id with owner 1 under the current module's
    // token. Returns how many installs reported Installed. The caller installs a type
    // context first when the registry demands one (ScopedDefaultTypeContext).
    //
    // A registry that also holds typed components (one owned by a Registry, say) must
    // use raw ids of 1000 and above, so they never collide with the ids typed test
    // components mint.
    inline std::size_t InstallRaw(Astra::ComponentRegistry& creg, std::initializer_list<Astra::ComponentID> ids)
    {
        const Astra::ModuleToken me = Astra::Detail::CurrentModuleIdentity().token;
        std::size_t installed = 0;
        for (const Astra::ComponentID id : ids)
        {
            if (creg.InstallOwned(id, 1u, RawDescriptor(id), me) == Astra::InstallResult::Installed)
                ++installed;
        }
        return installed;
    }

    inline std::size_t InstallRawRange(Astra::ComponentRegistry& creg, Astra::ComponentID first, Astra::ComponentID lastInclusive)
    {
        const Astra::ModuleToken me = Astra::Detail::CurrentModuleIdentity().token;
        std::size_t installed = 0;
        for (std::size_t id = first; id <= lastInclusive; ++id)
        {
            const auto cid = static_cast<Astra::ComponentID>(id);
            if (creg.InstallOwned(cid, 1u, RawDescriptor(cid), me) == Astra::InstallResult::Installed)
                ++installed;
        }
        return installed;
    }
}
