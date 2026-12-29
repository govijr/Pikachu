#include "compaction.hpp"

#include <cstdio>

using namespace ax;

static int failures = 0;
#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #test); ++failures; } } while (0)

int main() {
  CompactionPolicy p;
  CHECK(p.threshold(262144) == 131072 && p.threshold(200000) == 100000);  // 50% by default
  CHECK(p.threshold(1000000) == CompactionPolicy::kDefaultMost);          // but not so late that re-reading it all costs most
  CHECK(p.threshold(1000000, 100000) == 83333);                           // nor where the model's prices go up
  CHECK(p.threshold(1000000, 272000) == CompactionPolicy::kDefaultMost && p.threshold(0, 100000) == 83333);
  CHECK(p.threshold(49152) == 32768 && p.threshold(100000) == 64000);      // later than half of a small window
  CHECK(p.threshold(128000) == 64000 && p.threshold(131072) == 65536);     // half again from 128,000 on
  CHECK(p.threshold(32768) == 16384 && p.threshold(8192) == 4096);         // and never sooner than half
  CHECK(p.threshold(49152, 0, 20000) == 29152 && p.threshold(49152, 0, 40000) == 24576);  // with room for a long reply
  CHECK(CompactionPolicy::keep(32768) == 6553 && CompactionPolicy::keep(225000) == 20000);
  CHECK(CompactionPolicy::summary_words(32768) == 1024 && CompactionPolicy::summary_words(1000) == 400 &&
        CompactionPolicy::summary_words(225000) == 3000);
  CHECK(p.threshold(0) == CompactionPolicy::kUnknownWindow);               // the window isn't known

  CHECK(p.parse("50%") && p.threshold(49152) == 24576);  // a share that was asked for is kept
  CHECK(p.parse("70%") && p.percent == 70 && p.threshold(200000) == 140000 && p.describe() == "70% of the context window");
  CHECK(p.parse("300000") && p.tokens == 300000 && p.threshold(0) == 300000 && p.threshold(1000000) == 300000);
  CHECK(p.threshold(200000) == 190000);  // a fixed limit stays inside a smaller window
  CHECK(p.threshold(1000000, 100000) == 300000);  // and what was asked for is kept, whatever it costs
  CHECK(p.parse("40%") && p.tokens == 0 && p.threshold(100000) == 40000);  // a share replaces a fixed limit
  CHECK(p.threshold(1000000, 100000) == 400000);

  const CompactionPolicy before = p;
  for (const char* bad : {"", "%", "0%", "96%", "abc", "50 %", "999", "-5", "1e6", "12.5%"}) {
    CHECK(!p.parse(bad));
    CHECK(p.percent == before.percent && p.tokens == before.tokens);
  }
  if (failures) return 1;
  std::puts("all compaction tests passed");
}
