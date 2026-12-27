// PLB knucleotide benchmark in C++20.
// Build: clang++ -std=c++20 -O3 -DNDEBUG bench/knucleotide.cpp -o /tmp/knu_cpp
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

static int base_code(char c) {
  switch (c) {
    case 'A': return 0;
    case 'C': return 1;
    case 'T': return 2;
    default: return 3;  // G
  }
}

static std::string read_three(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  std::string line;
  bool found = false;
  std::string seq;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (!found) {
      if (line.rfind(">THREE", 0) == 0) {
        found = true;
      }
      continue;
    }
    if (!line.empty() && line[0] == '>') {
      break;
    }
    for (char c : line) {
      if (c != '\n' && c != '\r') {
        seq.push_back(static_cast<char>(std::toupper(
            static_cast<unsigned char>(c))));
      }
    }
  }
  return seq;
}

static int64_t count_overlap(const std::string& s, const std::string& pat) {
  int64_t count = 0;
  std::size_t pos = 0;
  while ((pos = s.find(pat, pos)) != std::string::npos) {
    ++count;
    ++pos;
  }
  return count;
}

static void print_pct(int64_t count, int64_t total) {
  int64_t scaled = (2 * count * 100000 + total) / (2 * total);
  std::cout << scaled / 1000 << '.' << std::setw(3) << std::setfill('0')
            << scaled % 1000 << std::setfill(' ');
}

static void print_sorted(std::vector<std::pair<int64_t, std::string>> rows,
                         int64_t total) {
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) return a.first > b.first;
    return a.second < b.second;
  });
  for (const auto& [count, name] : rows) {
    std::cout << name << ' ';
    print_pct(count, total);
    std::cout << '\n';
  }
  std::cout << '\n';
}

int main(int argc, char** argv) {
  std::string path = argc > 1 ? argv[1] : "25000_in";
  std::string seq = read_three(path);

  std::array<int64_t, 4> mono{};
  std::array<int64_t, 16> di{};
  for (std::size_t i = 0; i < seq.size(); ++i) {
    int a = base_code(seq[i]);
    ++mono[a];
    if (i + 1 < seq.size()) {
      int b = base_code(seq[i + 1]);
      ++di[a * 4 + b];
    }
  }
  static const char* mono_names[4] = {"A", "C", "T", "G"};
  std::vector<std::pair<int64_t, std::string>> mono_rows;
  for (int i = 0; i < 4; ++i) {
    mono_rows.emplace_back(mono[i], mono_names[i]);
  }
  print_sorted(std::move(mono_rows), static_cast<int64_t>(seq.size()));

  static const char* di_names[16] = {
      "AA", "AC", "AT", "AG", "CA", "CC", "CT", "CG",
      "TA", "TC", "TT", "TG", "GA", "GC", "GT", "GG"};
  std::vector<std::pair<int64_t, std::string>> di_rows;
  for (int i = 0; i < 16; ++i) {
    di_rows.emplace_back(di[i], di_names[i]);
  }
  print_sorted(std::move(di_rows),
               static_cast<int64_t>(seq.size()) - 1);

  static const char* patterns[5] = {
      "GGT", "GGTA", "GGTATT", "GGTATTTTAATT", "GGTATTTTAATTTATAGT"};
  for (const char* pat : patterns) {
    std::cout << count_overlap(seq, pat) << '\t' << pat << '\n';
  }
  return 0;
}
