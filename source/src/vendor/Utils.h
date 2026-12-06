// SuperSpot4 stand-in for MMDVMHost's Utils.h.
#pragma once
#include <string>
class CUtils {
public:
  static void dump(const char*, const unsigned char*, unsigned int) {}
  static void dump(int, const char*, const unsigned char*, unsigned int) {}
  static void bitsToByteBE(const bool* b, unsigned char& v) { v = 0; for (int i = 0; i < 8; i++) v |= b[i] ? (0x80U >> i) : 0; }
  static void bitsToByteLE(const bool* b, unsigned char& v) { v = 0; for (int i = 0; i < 8; i++) v |= b[i] ? (0x01U << i) : 0; }
  static void byteToBitsBE(unsigned char v, bool* b) { for (int i = 0; i < 8; i++) b[i] = (v & (0x80U >> i)) != 0; }
  static void byteToBitsLE(unsigned char v, bool* b) { for (int i = 0; i < 8; i++) b[i] = (v & (0x01U << i)) != 0; }
  static unsigned int countBits(unsigned int v) { return __builtin_popcount(v); }
};
