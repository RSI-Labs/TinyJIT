// PLB merkletrees benchmark in C++20 (unique_ptr-owned tree nodes).
// Build: clang++ -std=c++20 -O3 -DNDEBUG bench/merkletrees.cpp -o /tmp/mt_cpp
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>

struct Node {
  int64_t hash = -1;
  int64_t value = 0;
  std::unique_ptr<Node> left;
  std::unique_ptr<Node> right;

  static std::unique_ptr<Node> make(int depth) {
    auto n = std::make_unique<Node>();
    if (depth > 0) {
      int d = depth - 1;
      n->left = make(d);
      n->right = make(d);
    } else {
      n->value = 1;
    }
    return n;
  }
  int64_t get_hash() const { return hash; }
  void cal_hash() {
    if (hash != -1) return;
    if (value != 0) {
      hash = value;
    } else if (left && right) {
      left->cal_hash();
      right->cal_hash();
      hash = left->get_hash() + right->get_hash();
    }
  }
  bool check() const {
    if (hash == -1) return false;
    if (value != 0) return true;
    return left && right && left->check() && right->check();
  }
};

int main(int argc, char** argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 10;
  int max_depth = n < 6 ? 6 : n;
  int stretch_depth = max_depth + 1;
  auto stretch = Node::make(stretch_depth);
  stretch->cal_hash();
  std::cout << "stretch tree of depth " << stretch_depth
            << "\t root hash: " << stretch->get_hash()
            << " check: " << (stretch->check() ? "true" : "false") << "\n";
  auto long_lived = Node::make(max_depth);
  for (int depth = 4; depth <= max_depth; depth += 2) {
    int64_t iterations = 1LL << (max_depth - depth + 4);
    int64_t sum = 0;
    for (int64_t i = 0; i < iterations; ++i) {
      auto tree = Node::make(depth);
      tree->cal_hash();
      sum += tree->get_hash();
    }
    std::cout << iterations << "\t trees of depth " << depth
              << "\t root hash sum: " << sum << "\n";
  }
  long_lived->cal_hash();
  std::cout << "long lived tree of depth " << max_depth
            << "\t root hash: " << long_lived->get_hash()
            << " check: " << (long_lived->check() ? "true" : "false") << "\n";
  return 0;
}
