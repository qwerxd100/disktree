#undef NDEBUG
#define DISKTREE_TEST
#include "disktree.cpp"
#include <cassert>
#include <fstream>

int main() {
    setlocale(LC_ALL, "C.UTF-8");
    namespace fs = std::filesystem;
    char tmp[] = "/var/tmp/disktree-test-XXXXXX";
    string d = mkdtemp(tmp);
    fs::create_directories(d + "/a/node_modules/x/node_modules");
    auto file = [&](string p, size_t n) { std::ofstream(d + p) << string(n, 'x') << std::flush; };
    file("/big.MKV", 3 << 20);
    file("/a/node_modules/x/lib.js", 51 << 20);
    file("/a/package.json", 4096);
    fs::create_hard_link(d + "/big.MKV", d + "/a/same.mkv");
    fs::create_directory_symlink("/", d + "/loop");
    sync();  // btrfs allocates blocks when it writes to disk

    Node root{d, nullptr, 0, 0, true, 0, {}};
    Scanner s;
    s.run(&root);
    assert(root.size == (54u << 20) + 8192);  // 4096 each for the symlink and package.json; the hard link counts once, the symlink is not followed
    assert(s.files == 4);
    assert(biggestFiles(&root, 1)[0]->size == 51u << 20);
    assert(findPath(&root, d + "/a/node_modules/x/lib.js")->size == 51u << 20);
    assert(!findPath(&root, d + "-none/a"));
    auto c = cleanup(&root);
    assert(c.size() == 1 && c[0].size == 51u << 20);
    assert(string(kinds[kindOf(biggestFiles(&root, 2)[1])].name) == "video");
    fs::remove_all(d);

    auto r = squarify({6, 6, 4, 3, 2, 2, 1, 0}, {0, 0, 6, 4});
    double area = 0;
    for (auto& q : r) { area += q.w * q.h; assert(q.x >= -1e-9 && q.x + q.w <= 6 + 1e-9 && q.y + q.h <= 4 + 1e-9); }
    assert(r.size() == 7 && std::abs(area - 24) < 1e-6);
    assert(squarify({0, 0}, {0, 0, 6, 4}).empty());

    std::istringstream snap("     Total   Exclusive  Set shared  Filename\n 100 5 90 /.snapshots/1/snapshot\n 100 7 - /.snapshots/2/snapshot\n");
    auto sn = parseSnapshots(snap);
    assert(sn.size() == 2 && sn[0].size == 7 && sn[0].title == "Snapshot /.snapshots/2/snapshot");

    assert(fit("привет", 4) == L"при…" && fit("a\x1b\xff", 5) == L"a??  ");
    assert(human(1536) == "1.5 KiB");
    assert(width("при…") == 4 && width("") == 0 && num(1234567) == "1,234,567" && num(12) == "12");
    assert(root.files == 4);
    assert(shellQuote("a'b $(x)") == "'a'\\''b $(x)'");
    puts("ok");
}
