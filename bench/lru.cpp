// PLB lru benchmark in C++20.
// Build: clang++ -std=c++20 -O3 -DNDEBUG bench/lru.cpp -o /tmp/lru_cpp
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <list>
#include <unordered_map>
#include <utility>

class LCG {
 public:
  explicit LCG(uint32_t seed) : seed_(seed) {}

  uint32_t next() {
    seed_ = static_cast<uint32_t>(
        (1103515245ULL * seed_ + 12345ULL) % (1ULL << 31));
    return seed_;
  }

 private:
  uint32_t seed_;
};

class LRU {
 public:
  explicit LRU(size_t capacity) : capacity_(capacity) {}

  bool get(int key, int* value) {
    auto it = index_.find(key);
    if (it == index_.end()) {
      return false;
    }
    items_.splice(items_.end(), items_, it->second);
    *value = it->second->second;
    return true;
  }

  void put(int key, int value) {
    auto it = index_.find(key);
    if (it != index_.end()) {
      it->second->second = value;
      items_.splice(items_.end(), items_, it->second);
      return;
    }
    if (items_.size() >= capacity_) {
      index_.erase(items_.front().first);
      items_.pop_front();
    }
    items_.emplace_back(key, value);
    index_[key] = std::prev(items_.end());
  }

 private:
  size_t capacity_;
  std::list<std::pair<int, int>> items_;
  std::unordered_map<int, std::list<std::pair<int, int>>::iterator> index_;
};

int main(int argc, char** argv) {
  int size = argc > 1 ? std::atoi(argv[1]) : 100;
  int n = argc > 2 ? std::atoi(argv[2]) : 10000;
  uint32_t mod = static_cast<uint32_t>(size) * 10u;

  LCG rng0(0);
  LCG rng1(1);
  LRU lru(static_cast<size_t>(size));
  int hit = 0;
  int missed = 0;
  int value = 0;

  for (int i = 0; i < n; ++i) {
    uint32_t n0 = rng0.next() % mod;
    lru.put(static_cast<int>(n0), static_cast<int>(n0));
    uint32_t n1 = rng1.next() % mod;
    if (lru.get(static_cast<int>(n1), &value)) {
      ++hit;
    } else {
      ++missed;
    }
  }

  std::cout << hit << "\n" << missed << "\n";
  return 0;
}
