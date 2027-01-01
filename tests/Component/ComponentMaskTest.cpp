#include <gtest/gtest.h>
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <iterator>
#include <random>
#include <set>
#include <vector>
#include <Astra/Archetype/Archetype.hpp>
#include <Astra/Component/Component.hpp>
#include <Astra/Container/FlatMap.hpp>

// Raw ids only: nothing here mints a TypeID. Ids at or past the threshold are
// written relative to it, so changing kHotComponentThreshold changes no test.

namespace
{
    using Astra::ComponentID;
    using Astra::ComponentMask;
    using Astra::INVALID_COMPONENT;

    constexpr ComponentID H = Astra::kHotComponentThreshold;

    ComponentMask MaskOf(std::initializer_list<ComponentID> ids)
    {
        ComponentMask m;
        for (ComponentID id : ids)
            m.Set(id);
        return m;
    }

    std::vector<ComponentID> Visit(const ComponentMask& m)
    {
        std::vector<ComponentID> out;
        m.ForEachSetBit([&](ComponentID id) { out.push_back(id); });
        return out;
    }

    bool Normalized(const ComponentMask& m)
    {
        return m.spill.empty() || m.spill.back() != 0;
    }

    TEST(ComponentMask, HotIdIsBitEqualToId)
    {
        ComponentMask m = MaskOf({5, ComponentID(H - 1)});
        EXPECT_TRUE(m.hot.Test(5));
        EXPECT_TRUE(m.hot.Test(H - 1));
        EXPECT_TRUE(m.spill.empty());
        EXPECT_FALSE(m.HasCold());
    }

    TEST(ComponentMask, ThresholdIdIsCold)
    {
        ComponentMask m = MaskOf({H});
        EXPECT_TRUE(m.Test(H));
        EXPECT_FALSE(m.hot.Any());
        ASSERT_EQ(m.spill.size(), 1u);
        EXPECT_EQ(m.spill[0], 1u);
        EXPECT_TRUE(m.HasCold());
    }

    TEST(ComponentMask, HighIdGrowsSpill)
    {
        ComponentMask m = MaskOf({65534});
        EXPECT_TRUE(m.Test(65534));
        EXPECT_EQ(m.Count(), 1u);
        EXPECT_EQ(m.spill.size(), std::size_t(65534 - H) / 64 + 1);
    }

    TEST(ComponentMask, InvalidIdNeverSet)
    {
        ComponentMask m;
        for (ComponentID id = 0; id < H; ++id)
            m.Set(id);
        m.Set(1000);
        EXPECT_FALSE(m.Test(INVALID_COMPONENT));
#ifdef ASTRA_BUILD_DEBUG
        EXPECT_DEATH({ m.Set(INVALID_COMPONENT); }, "");
#else
        const ComponentMask before = m;
        m.Set(INVALID_COMPONENT);
        EXPECT_TRUE(m == before);
        EXPECT_FALSE(m.Test(INVALID_COMPONENT));
#endif
    }

    TEST(ComponentMask, ResetTrimsSpill)
    {
        ComponentMask m = MaskOf({ComponentID(H + 44), 1000});
        m.Reset(1000);
        EXPECT_EQ(m.spill.size(), 1u);
        EXPECT_TRUE(m.Test(H + 44));
        m.Reset(H + 44);
        EXPECT_TRUE(m.spill.empty());
        EXPECT_TRUE(m == ComponentMask{});
        // Resetting an id the spill never reached changes nothing.
        m.Reset(5000);
        EXPECT_TRUE(m.spill.empty());
    }

    TEST(ComponentMask, EqualityAndHashIgnoreHistory)
    {
        ComponentMask a = MaskOf({3, 1000});
        a.Reset(1000);
        const ComponentMask b = MaskOf({3});
        EXPECT_TRUE(a == b);
        EXPECT_EQ(a.GetHash(), b.GetHash());
        EXPECT_EQ(Astra::ComponentMaskHash{}(a), Astra::ComponentMaskHash{}(b));
    }

    TEST(ComponentMask, HasAllAcrossHotAndCold)
    {
        const ComponentMask m = MaskOf({3, ComponentID(H + 44)});
        EXPECT_TRUE(m.HasAll(MaskOf({3})));
        EXPECT_TRUE(m.HasAll(MaskOf({ComponentID(H + 44)})));
        EXPECT_TRUE(m.HasAll(ComponentMask{}));
        EXPECT_FALSE(m.HasAll(MaskOf({3, ComponentID(H + 45)})));
        EXPECT_FALSE(m.HasAll(MaskOf({4})));
        EXPECT_FALSE(MaskOf({3}).HasAll(MaskOf({ComponentID(H + 44)})));
        // A longer spill on the required side never matches a shorter one.
        EXPECT_FALSE(m.HasAll(MaskOf({ComponentID(H + 44), 5000})));
    }

    TEST(ComponentMask, AndOrNormalize)
    {
        const ComponentMask a = MaskOf({3, ComponentID(H + 44)}) & MaskOf({ComponentID(H + 44)});
        EXPECT_TRUE(a == MaskOf({ComponentID(H + 44)}));
        const ComponentMask b = MaskOf({3, 1000}) & MaskOf({3});
        EXPECT_TRUE(b.spill.empty());
        const ComponentMask c = MaskOf({3, 1000}) & MaskOf({3, ComponentID(H + 44)});
        EXPECT_TRUE(c.spill.empty());
        EXPECT_TRUE(c == MaskOf({3}));
        const ComponentMask d = MaskOf({3}) | MaskOf({1000});
        EXPECT_EQ(d.Count(), 2u);
        ComponentMask e = MaskOf({1000});
        e |= MaskOf({3, ComponentID(H + 44)});
        EXPECT_TRUE(e == MaskOf({3, ComponentID(H + 44), 1000}));
    }

    TEST(ComponentMask, ForEachSetBitAscending)
    {
        const ComponentMask m = MaskOf({1000, 3, H, ComponentID(H - 1)});
        const std::vector<ComponentID> expected{3, ComponentID(H - 1), H, 1000};
        EXPECT_EQ(Visit(m), expected);
        EXPECT_EQ(m.FirstSetBit(), 3);
        EXPECT_EQ(ComponentMask{}.FirstSetBit(), INVALID_COMPONENT);
        EXPECT_EQ(MaskOf({5000}).FirstSetBit(), 5000);
    }

    TEST(ComponentMask, FlatMapKey)
    {
        Astra::FlatMap<ComponentMask, int, Astra::ComponentMaskHash> map;
        std::vector<ComponentMask> keys;
        for (int i = 0; i < 200; ++i)
        {
            ComponentMask m = MaskOf({ComponentID(i % 97), ComponentID(i / 97 + 100)});
            if (i % 2 == 0)
                m.Set(ComponentID(H + i * 7));
            keys.push_back(m);
            map.Insert({m, i});
        }
        ASSERT_EQ(map.Size(), 200u);
        for (int i = 0; i < 200; ++i)
        {
            auto it = map.Find(keys[i]);
            ASSERT_NE(it, map.end()) << i;
            EXPECT_EQ(it->second, i);
        }
        EXPECT_EQ(map.Find(MaskOf({ComponentID(H + 1)})), map.end());
    }

    // A bare hot bitmap is a probe key for the hot-only mask with the same bits: equal
    // hashes, equal under ComponentMaskEqual, and never equal to a mask with a cold id.
    TEST(ComponentMask, HotBitsProbeKeyMatchesHotOnlyMask)
    {
        const Astra::ComponentMaskHash hash;
        const Astra::ComponentMaskEqual equal;
        const ComponentMask hotOnly = MaskOf({3, 64, ComponentID(H - 1)});
        ComponentMask::HotBits hot;
        hot.Set(3);
        hot.Set(64);
        hot.Set(H - 1);
        EXPECT_EQ(hash(hot), hash(hotOnly));
        EXPECT_TRUE(equal(hotOnly, hot));

        ComponentMask withCold = hotOnly;
        withCold.Set(ComponentID(H + 5));
        EXPECT_FALSE(equal(withCold, hot));
        EXPECT_TRUE(equal(withCold, withCold));
        EXPECT_FALSE(equal(withCold, hotOnly));

        ComponentMask::HotBits other = hot;
        other.Set(4);
        EXPECT_FALSE(equal(hotOnly, other));
        EXPECT_FALSE(equal(ComponentMask{}, hot));
        EXPECT_TRUE(equal(ComponentMask{}, ComponentMask::HotBits{}));
    }

    // Probing a mask map with a hot bitmap finds exactly the entry a full-mask probe finds,
    // including when the map also holds masks with the same hot bits plus cold ids.
    TEST(ComponentMask, HeterogeneousLookupFindsTheFullMaskEntry)
    {
        Astra::FlatMap<ComponentMask, int, Astra::ComponentMaskHash, Astra::ComponentMaskEqual> map;
        std::vector<ComponentMask> keys;
        for (int i = 0; i < 300; ++i)
        {
            // Entry i with i % 3 == 1 has entry i - 1's hot bits plus a cold id.
            const int j = i % 3 == 1 ? i - 1 : i;
            ComponentMask m = MaskOf({ComponentID(j % 97), ComponentID(j / 97 + 100)});
            if (i % 3 == 1)
                m.Set(ComponentID(H + i));
            keys.push_back(m);
            map.Insert({m, i});
        }
        ASSERT_EQ(map.Size(), 300u);
        for (int i = 0; i < 300; ++i)
        {
            const int* byMask = map.TryGet(keys[i]);
            ASSERT_NE(byMask, nullptr) << i;
            EXPECT_EQ(*byMask, i);
            const int* byHot = map.TryGet(keys[i].hot);
            if (keys[i].HasCold())
            {
                // The hot bitmap names the hot-only mask with those bits, never this one.
                ASSERT_NE(byHot, nullptr) << i;
                EXPECT_EQ(*byHot, i - 1);
            }
            else
            {
                ASSERT_NE(byHot, nullptr) << i;
                EXPECT_EQ(byHot, byMask) << i;
            }
        }
        ComponentMask::HotBits absent;
        absent.Set(99);
        EXPECT_EQ(map.TryGet(absent), nullptr);
    }

    // A real hash almost never sends a mask and its hot half to the same slot, so the
    // equality predicate alone is what this pins: with a hash of eight values, a mask that
    // adds a cold id lands where the probe for its hot bits looks, and must not match.
    struct EightValueHash
    {
        std::size_t operator()(const ComponentMask& mask) const noexcept { return mask.GetHash() & 7; }
        std::size_t operator()(const ComponentMask::HotBits& hot) const noexcept { return hot.GetHash() & 7; }
    };

    TEST(ComponentMask, CollidingColdMaskIsNotTheHotProbesEntry)
    {
        Astra::FlatMap<ComponentMask, int, EightValueHash, Astra::ComponentMaskEqual> map;
        const ComponentMask hotOnly = MaskOf({3, 7});
        int colliding = 0;
        for (int i = 0; i < 64; ++i)
        {
            ComponentMask m = hotOnly;
            m.Set(ComponentID(H + i));
            colliding += EightValueHash{}(m) == EightValueHash{}(hotOnly.hot) ? 1 : 0;
            map.Insert({m, i});
        }
        ASSERT_GT(colliding, 0) << "no mask shares the probe's hash: the test proves nothing";
        ASSERT_EQ(map.Size(), 64u);

        EXPECT_EQ(map.TryGet(hotOnly.hot), nullptr);
        EXPECT_EQ(map.TryGet(hotOnly), nullptr);

        map.Insert({hotOnly, 1000});
        const int* found = map.TryGet(hotOnly.hot);
        ASSERT_NE(found, nullptr);
        EXPECT_EQ(*found, 1000);
        for (int i = 0; i < 64; ++i)
        {
            ComponentMask m = hotOnly;
            m.Set(ComponentID(H + i));
            const int* cold = map.TryGet(m);
            ASSERT_NE(cold, nullptr) << i;
            EXPECT_EQ(*cold, i);
        }
    }

    // The typed pack builder: hot packs fill the bitmap, any cold id fails the whole pack
    // and leaves the bitmap untouched.
    TEST(ComponentMask, SetHotBitsAllOrNothing)
    {
        ComponentMask::HotBits hot;
        EXPECT_TRUE(Astra::Detail::SetHotBits(hot, ComponentID(0), ComponentID(63), ComponentID(H - 1)));
        EXPECT_TRUE(hot == MaskOf({0, 63, ComponentID(H - 1)}).hot);

        ComponentMask::HotBits cold;
        EXPECT_FALSE(Astra::Detail::SetHotBits(cold, ComponentID(5), H));
        EXPECT_FALSE(Astra::Detail::SetHotBits(cold, ComponentID(H + 300)));
        EXPECT_FALSE(Astra::Detail::SetHotBits(cold, ComponentID(1), INVALID_COMPONENT));
        EXPECT_TRUE(cold.None());

        // An empty pack is all hot: its key is the empty bitmap.
        ComponentMask::HotBits none;
        EXPECT_TRUE(Astra::Detail::SetHotBits(none));
        EXPECT_TRUE(none.None());
    }

    // Equality is a branch-free word compare: a difference in any one word is found.
    TEST(ComponentMask, HotBitsEqualityEveryWord)
    {
        for (std::size_t id = 0; id < H; ++id)
        {
            ComponentMask::HotBits a;
            ComponentMask::HotBits b;
            a.Set(id);
            EXPECT_FALSE(a == b) << id;
            b.Set(id);
            EXPECT_TRUE(a == b) << id;
        }
        static_assert(alignof(ComponentMask::HotBits) == 16, "the hot bitmap is a 16-aligned stack key");
    }

    TEST(ComponentMask, LegacyWordsHelpers)
    {
        EXPECT_EQ(Astra::Detail::LegacyMaskWord(MaskOf({3, 130}), 2), 1ull << 2);
        EXPECT_EQ(Astra::Detail::LegacyMaskWord(MaskOf({3, 130}), 0), 1ull << 3);
        // A word index past the hot bitmap reads the spill.
        constexpr std::size_t hotWords = ComponentMask::HOT_WORDS;
        EXPECT_EQ(Astra::Detail::LegacyMaskWord(MaskOf({ComponentID(H + 1)}), hotWords), 1ull << 1);
        EXPECT_EQ(Astra::Detail::LegacyMaskWord(MaskOf({ComponentID(H + 1)}), hotWords + 1), 0u);
        EXPECT_EQ(Astra::Detail::MaskFitsLegacyWords(MaskOf({200})), Astra::kLegacyArchiveMaskWords * 64 > 200);
        EXPECT_TRUE(Astra::Detail::MaskFitsLegacyWords(MaskOf({0, 63})));
        EXPECT_FALSE(Astra::Detail::MaskFitsLegacyWords(MaskOf({0, ComponentID(H + 1)})));
    }

    TEST(ComponentMask, IntersectsMatchesAndAny)
    {
        const std::pair<ComponentMask, ComponentMask> pairs[] = {
            {MaskOf({3}), MaskOf({4})},
            {MaskOf({3}), MaskOf({3})},
            {MaskOf({3, ComponentID(H + 44)}), MaskOf({ComponentID(H + 44)})},
            {MaskOf({3, 1000}), MaskOf({ComponentID(H + 44)})},
            {ComponentMask{}, ComponentMask{}},
            {MaskOf({200}), MaskOf({200, 5000})},
        };
        for (const auto& [a, b] : pairs)
        {
            EXPECT_EQ(a.Intersects(b), (a & b).Any());
            EXPECT_EQ(b.Intersects(a), (b & a).Any());
        }
    }

    // Every ComponentMask operation against a std::set model, plus the normal form
    // (no trailing zero spill word) that equality and the hash depend on.
    TEST(ComponentMaskFuzz, DifferentialVsStdSet)
    {
        std::mt19937_64 rng(0xC0DE);
        auto randomId = [&]() -> ComponentID
        {
            const uint64_t r = rng() % 100;
            if (r < 70) return ComponentID(rng() % H);
            if (r < 95) return ComponentID(H + rng() % 512);
            return ComponentID(H + 512 + rng() % (65534 - (H + 512) + 1));
        };
        using Model = std::set<ComponentID>;
        ComponentMask m[3];
        Model s[3];

        auto check = [&](int k, int round)
        {
            const ComponentMask& mask = m[k];
            const Model& model = s[k];
            ASSERT_TRUE(Normalized(mask)) << "mask " << k << " round " << round;
            ASSERT_EQ(mask.Count(), model.size()) << round;
            ASSERT_EQ(mask.Any(), !model.empty()) << round;
            ASSERT_EQ(mask.None(), model.empty()) << round;
            ASSERT_EQ(mask.HasCold(), !model.empty() && *model.rbegin() >= H) << round;
            const std::vector<ComponentID> visited = Visit(mask);
            ASSERT_TRUE(std::equal(visited.begin(), visited.end(), model.begin(), model.end())) << round;
            ASSERT_EQ(mask.FirstSetBit(), model.empty() ? INVALID_COMPONENT : *model.begin()) << round;
            for (ComponentID id : model)
                ASSERT_TRUE(mask.Test(id)) << id << " round " << round;
        };
        auto checkPair = [&](int a, int b, int round)
        {
            ASSERT_EQ(m[a].HasAll(m[b]), std::includes(s[a].begin(), s[a].end(), s[b].begin(), s[b].end())) << round;
            Model common;
            std::set_intersection(s[a].begin(), s[a].end(), s[b].begin(), s[b].end(), std::inserter(common, common.end()));
            ASSERT_EQ(m[a].Intersects(m[b]), !common.empty()) << round;
            const bool equal = s[a] == s[b];
            ASSERT_EQ(m[a] == m[b], equal) << round;
            if (equal)
            {
                ASSERT_EQ(m[a].GetHash(), m[b].GetHash()) << round;
            }
        };

        for (int round = 0; round < 20000; ++round)
        {
            const int k = int(rng() % 2);
            const ComponentID id = randomId();
            if (rng() % 2)
            {
                m[k].Set(id);
                s[k].insert(id);
            }
            else
            {
                m[k].Reset(id);
                s[k].erase(id);
            }
            ASSERT_EQ(m[k].Test(id), s[k].count(id) == 1) << round;
            // Ids the model does not hold must test false.
            const ComponentID probe = randomId();
            ASSERT_EQ(m[k].Test(probe), s[k].count(probe) == 1) << round;

            if (round % 16 == 0)
            {
                Model r;
                switch (rng() % 3)
                {
                    case 0:
                        m[2] = m[0] & m[1];
                        std::set_intersection(s[0].begin(), s[0].end(), s[1].begin(), s[1].end(), std::inserter(r, r.end()));
                        s[2] = r;
                        break;
                    case 1:
                        m[2] = m[0] | m[1];
                        std::set_union(s[0].begin(), s[0].end(), s[1].begin(), s[1].end(), std::inserter(r, r.end()));
                        s[2] = r;
                        break;
                    default:
                    {
                        const int src = int(rng() % 2);
                        m[2] |= m[src];
                        s[2].insert(s[src].begin(), s[src].end());
                        break;
                    }
                }
                ASSERT_NO_FATAL_FAILURE(check(2, round));
                ASSERT_NO_FATAL_FAILURE(checkPair(2, 0, round));
                ASSERT_NO_FATAL_FAILURE(checkPair(0, 2, round));
                ASSERT_NO_FATAL_FAILURE(checkPair(1, 2, round));
            }
            ASSERT_NO_FATAL_FAILURE(check(k, round));
            ASSERT_NO_FATAL_FAILURE(checkPair(0, 1, round));
            ASSERT_NO_FATAL_FAILURE(checkPair(1, 0, round));
        }
    }
}
