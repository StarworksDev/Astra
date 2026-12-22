#include <gtest/gtest.h>
#include <bitset>
#include <cstdint>
#include <random>
#include <Astra/Container/Bitmap.hpp>

namespace
{
    TEST(BitmapFuzz, DifferentialVsBitset)
    {
        std::mt19937_64 rng(0xB17B17);
        Astra::Bitmap<128> dut;
        std::bitset<128> ref;
        for (int op = 0; op < 50000; ++op)
        {
            const size_t idx = rng() % 128;
            switch (rng() % 3)
            {
                case 0: dut.Set(idx);   ref.set(idx);   break;
                case 1: dut.Reset(idx); ref.reset(idx); break;
                case 2: ASSERT_EQ(dut.Test(idx), ref.test(idx)) << idx << " op=" << op; break;
            }
            ASSERT_EQ(dut.Count(), ref.count()) << "op=" << op;
            ASSERT_EQ(dut.Any(),   ref.any())   << "op=" << op;
            ASSERT_EQ(dut.None(),  ref.none())  << "op=" << op;
        }
    }

    TEST(BitmapFuzz, HasAllMatchesManualCheck)
    {
        std::mt19937_64 rng(0xCAFE);
        for (int trial = 0; trial < 2000; ++trial)
        {
            Astra::Bitmap<128> a, mask;
            std::bitset<128> ra, rmask;
            for (int i = 0; i < 24; ++i)
            {
                size_t x = rng() % 128; a.Set(x);    ra.set(x);
                size_t y = rng() % 128; mask.Set(y); rmask.set(y);
            }
            const bool expected = (ra & rmask) == rmask;
            ASSERT_EQ(a.HasAll(mask), expected) << "trial=" << trial;
        }
    }

    TEST(BitmapFuzz, BitwiseOpsMatchBitset)
    {
        std::mt19937_64 rng(0xFAC4DE);
        for (int trial = 0; trial < 2000; ++trial)
        {
            Astra::Bitmap<128> a, b;
            std::bitset<128> ra, rb;
            for (int i = 0; i < 32; ++i)
            {
                size_t x = rng() % 128; a.Set(x); ra.set(x);
                size_t y = rng() % 128; b.Set(y); rb.set(y);
            }
            const auto andRes = a & b;
            const auto orRes  = a | b;
            const auto randRes = ra & rb;
            const auto rorRes  = ra | rb;
            for (size_t i = 0; i < 128; ++i)
            {
                ASSERT_EQ(andRes.Test(i), randRes.test(i)) << i;
                ASSERT_EQ(orRes.Test(i),  rorRes.test(i))  << i;
            }
        }
    }

    // A 4-word bitmap compares in two 128-bit lanes: a difference confined to either
    // lane, or to both, must be seen by HasAll and operator==.
    TEST(BitmapFuzz, HasAllAndEqualityAt256)
    {
        std::mt19937_64 rng(0x256256);
        for (int trial = 0; trial < 4000; ++trial)
        {
            Astra::Bitmap<256> a, mask;
            std::bitset<256> ra, rmask;
            const int setCount = 1 + int(rng() % 40);
            for (int i = 0; i < setCount; ++i)
            {
                size_t x = rng() % 256; a.Set(x);    ra.set(x);
                size_t y = rng() % 256; mask.Set(y); rmask.set(y);
            }
            ASSERT_EQ(a.HasAll(mask), (ra & rmask) == rmask) << "trial=" << trial;
            ASSERT_EQ(a == mask, ra == rmask) << "trial=" << trial;

            // A copy that differs in one bit, in any of the four words.
            Astra::Bitmap<256> b = a;
            std::bitset<256> rb = ra;
            const size_t flip = rng() % 256;
            if (rb.test(flip)) { b.Reset(flip); rb.reset(flip); }
            else               { b.Set(flip);   rb.set(flip); }
            ASSERT_FALSE(a == b) << "trial=" << trial << " flip=" << flip;
            ASSERT_EQ(a.HasAll(b), (ra & rb) == rb) << "trial=" << trial << " flip=" << flip;
            ASSERT_EQ(b.HasAll(a), (rb & ra) == ra) << "trial=" << trial << " flip=" << flip;
            ASSERT_TRUE(a.HasAll(a));
            ASSERT_TRUE(a == a);
        }
    }

    TEST(BitmapFuzz, OutOfBoundsIsNoop)
    {
        // Task 11: Set/Reset now assert loudly on out-of-range indices in Debug
        // (component ID space overflow guard) instead of silently ignoring them.
        // Release builds keep the old no-op fallback since ASTRA_ASSERT compiles out.
#ifdef ASTRA_BUILD_DEBUG
        Astra::Bitmap<128> b;
        EXPECT_DEATH({ b.Set(128); }, "");
        EXPECT_DEATH({ b.Reset(0); b.Set(9999); }, "");
#else
        Astra::Bitmap<128> b;
        b.Set(128);
        b.Set(9999);
        EXPECT_TRUE(b.None());
        EXPECT_FALSE(b.Test(128));
#endif
    }
}
