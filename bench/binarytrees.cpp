// PLB binarytrees benchmark in C++20 (unique_ptr-owned tree nodes).
// Build: clang++ -std=c++20 -O3 -DNDEBUG bench/binarytrees.cpp -o /tmp/bt_cpp
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>

struct Node {
  std::unique_ptr<Node> left;
  std::unique_ptr<Node> right;

  static std::unique_ptr<Node> make(int depth) {
    auto node = std::make_unique<Node>();
    if (depth > 0) {
      int d = depth - 1;
      node->left = make(d);
      node->right = make(d);
    }
    return node;
  }
};

static int64_t check_tree(const Node& node) {
  if (!node.left) {
    return 1;
  }
  return 1 + check_tree(*node.left) + check_tree(*node.right);
}

static int64_t make_check(int depth) {
  auto tree = Node::make(depth);
  return check_tree(*tree);
}

int main(int argc, char** argv) {
  int n = argc > 1 ? std::atoi(argv[1]) : 10;
  int max_depth = n < 6 ? 6 : n;
  int stretch_depth = max_depth + 1;

  std::cout << "stretch tree of depth " << stretch_depth
            << "\t check: " << make_check(stretch_depth) << "\n";

  auto long_lived = Node::make(max_depth);
  for (int depth = 4; depth <= max_depth; depth += 2) {
    int64_t iterations = 1LL << (max_depth - depth + 4);
    int64_t sum = 0;
    for (int64_t i = 0; i < iterations; ++i) {
      sum += make_check(depth);
    }
    std::cout << iterations << "\t trees of depth " << depth
              << "\t check: " << sum << "\n";
  }

  std::cout << "long lived tree of depth " << max_depth
            << "\t check: " << check_tree(*long_lived) << "\n";
  return 0;
}
