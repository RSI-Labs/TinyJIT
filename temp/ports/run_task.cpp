#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

int main() {
  const char *path = "temp/state.txt";
  for (int i = 0; i < 100; i++) {
    unsigned r = (unsigned)(std::rand() % 1000000);
    std::string s = std::to_string(r) + "\n";
    {
      std::ofstream out(path, std::ios::binary | std::ios::trunc);
      if (!out) return 1;
      out << s;
      if (!out) return 1;
    }
    {
      std::ifstream in(path, std::ios::binary);
      if (!in) return 1;
      std::string back((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
      if (back != s) return 2;
    }
  }
  std::cout << "ok 100\n";
  return 0;
}
