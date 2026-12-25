/* popcount.cpp -- g++ calls this for __builtin_popcountl where the processor's own instruction is not allowed */
extern "C" int __popcountdi2(unsigned long v)
{
    v -= v >> 1 & 0x5555555555555555;
    v = (v & 0x3333333333333333) + (v >> 2 & 0x3333333333333333);
    return static_cast<int>(((v + (v >> 4)) & 0x0f0f0f0f0f0f0f0f) * 0x0101010101010101 >> 56);
}
