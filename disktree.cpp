// disktree: what takes up disk space, like WizTree but in the terminal. Read-only, it never deletes anything.
#define _XOPEN_SOURCE_EXTENDED 1
#include <algorithm>
#include <atomic>
#include <climits>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <linux/btrfs.h>
#include <locale.h>
#include <map>
#include <mutex>
#include <ncurses.h>
#include <pwd.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
#include <unistd.h>
#include <vector>

using std::string;

struct Node {
    string name;
    Node* parent = nullptr;
    uint64_t size = 0;
    time_t mtime = 0;
    bool dir = false;
    uint64_t files = 0;
    std::vector<Node*> kids;  // live until the program exits, so they are never freed
};

string pathOf(const Node* n) {
    if (!n->parent) return n->name;
    string p = pathOf(n->parent);
    return (p == "/" ? "" : p) + "/" + n->name;
}

string shellQuote(string s) {
    for (size_t i = 0; (i = s.find('\'', i)) != string::npos; i += 4) s.replace(i, 1, "'\\''");
    return "'" + s + "'";
}

// ---------- scanning ----------
struct Scanner {
    std::atomic<uint64_t> files{0}, denied{0};
    std::atomic<bool> done{false};
    std::vector<string> snapshots;

    void run(Node* root) {
        int fd = open(root->name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        btrfs_ioctl_fs_info_args info{};
        btrfs = fd >= 0 && ioctl(fd, BTRFS_IOC_FS_INFO, &info) == 0;
        memcpy(fsid, info.fsid, sizeof fsid);
        if (fd >= 0) close(fd);
        queue.push_back(root);
        pending = 1;
        std::vector<std::thread> pool;
        for (unsigned i = 0; i < std::max(2u, std::thread::hardware_concurrency()); ++i)
            pool.emplace_back([this] { work(); });
        for (auto& t : pool) t.join();
        total(root);
        done = true;
    }

private:
    std::mutex m;
    std::condition_variable cv;
    std::vector<Node*> queue;
    size_t pending = 0;
    bool btrfs = false;
    uint8_t fsid[BTRFS_FSID_SIZE]{};
    std::mutex seenM;
    std::set<std::pair<dev_t, ino_t>> seen;  // hard links and subvolumes met twice

    bool firstTime(const struct stat& st) {
        std::lock_guard l(seenM);
        return seen.insert({st.st_dev, st.st_ino}).second;
    }

    void work() {
        std::unique_lock l(m);
        for (;;) {
            cv.wait(l, [this] { return !queue.empty() || pending == 0; });
            if (queue.empty()) return;
            Node* n = queue.back();
            queue.pop_back();
            l.unlock();
            std::vector<Node*> sub = scan(n);
            l.lock();
            pending += sub.size();
            queue.insert(queue.end(), sub.begin(), sub.end());
            if (--pending == 0 || !sub.empty()) cv.notify_all();
        }
    }

    // Btrfs subvolumes differ in st_dev but share one disk: compare the filesystem id instead.
    bool sameDisk(int fd) {
        btrfs_ioctl_fs_info_args info{};
        return btrfs && ioctl(fd, BTRFS_IOC_FS_INFO, &info) == 0 && memcmp(info.fsid, fsid, sizeof fsid) == 0;
    }

    // A snapshot that sits as a folder inside another subvolume (mounted subvolumes do not count).
    static bool isSnapshot(int fd) {
        struct statx sx;
        if (statx(fd, "", AT_EMPTY_PATH, STATX_INO, &sx) != 0 || sx.stx_attributes & STATX_ATTR_MOUNT_ROOT) return false;
        btrfs_ioctl_get_subvol_info_args info{};
        if (ioctl(fd, BTRFS_IOC_GET_SUBVOL_INFO, &info) != 0) return false;
        return std::any_of(info.parent_uuid, info.parent_uuid + BTRFS_UUID_SIZE, [](uint8_t b) { return b != 0; });
    }

    std::vector<Node*> scan(Node* n) {
        std::vector<Node*> sub;
        int fd = open(pathOf(n).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (n->parent ? O_NOFOLLOW : 0));
        if (fd < 0) { ++denied; return sub; }
        struct stat self{};
        fstat(fd, &self);
        DIR* d = fdopendir(fd);
        if (!d) { close(fd); return sub; }
        while (dirent* e = readdir(d)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            struct stat st;
            if (fstatat(fd, e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
            bool isDir = S_ISDIR(st.st_mode);
            if (isDir && st.st_dev != self.st_dev) {
                int c = openat(fd, e->d_name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
                bool ok = c >= 0 && sameDisk(c) && firstTime(st);
                // Snapshots share blocks with the live system: in the total they would be counted twice.
                if (ok && isSnapshot(c)) {
                    std::lock_guard l(seenM);
                    snapshots.push_back(pathOf(n) + (n->parent || n->name != "/" ? "/" : "") + e->d_name);
                    ok = false;
                }
                if (c >= 0) close(c);
                if (!ok) continue;
            }
            if (!isDir && st.st_nlink > 1 && !firstTime(st)) continue;
            Node* k = new Node{e->d_name, n, static_cast<uint64_t>(st.st_blocks) * 512, st.st_mtime, isDir, 0, {}};
            n->kids.push_back(k);
            if (isDir) sub.push_back(k); else ++files;
        }
        closedir(d);
        return sub;
    }

    static void total(Node* n) {
        for (Node* k : n->kids) {
            if (k->dir) total(k);
            n->size += k->size;
            n->files += k->dir ? k->files : 1;
        }
        std::sort(n->kids.begin(), n->kids.end(), [](Node* a, Node* b) { return a->size > b->size; });
    }
};

// ---------- the "Large files" and "Clean up" tabs ----------
void walk(Node* n, const std::function<bool(Node*)>& f) {
    if (f(n)) for (Node* k : n->kids) walk(k, f);
}

std::vector<Node*> biggestFiles(Node* root, size_t limit) {
    std::vector<Node*> all;
    walk(root, [&](Node* n) { if (!n->dir) all.push_back(n); return true; });
    limit = std::min(limit, all.size());
    std::partial_sort(all.begin(), all.begin() + limit, all.end(), [](Node* a, Node* b) { return a->size > b->size; });
    all.resize(limit);
    return all;
}

Node* findPath(Node* root, const string& path) {
    string base = root->name == "/" ? "" : root->name;
    if (path == root->name) return root;
    if (!path.starts_with(base + "/")) return nullptr;
    std::istringstream parts(path.substr(base.size() + 1));
    Node* n = root;
    for (string p; n && std::getline(parts, p, '/');) {
        auto it = std::find_if(n->kids.begin(), n->kids.end(), [&](Node* k) { return k->name == p; });
        n = it == n->kids.end() ? nullptr : *it;
    }
    return n;
}

struct Item { string title, hint; uint64_t size; Node* node; };

string homeDir() {
    const char* u = getenv("SUDO_USER");
    passwd* pw = u ? getpwnam(u) : getpwuid(getuid());
    return pw ? pw->pw_dir : "/root";
}

std::vector<Item> cleanup(Node* root) {
    string h = homeDir();
    const struct { string path, title, hint; } known[] = {
        {"/var/cache/pacman/pkg", "Pacman cache", "sudo paccache -rk1"},
        {"/var/lib/flatpak", "Flatpak (system)", "flatpak uninstall --unused"},
        {h + "/.local/share/flatpak", "Flatpak (user)", "flatpak uninstall --user --unused"},
        {h + "/.var/app", "Flatpak app data", "look inside first"},
        {h + "/.cache", "App caches", "close the apps, then delete what you don't need"},
        {h + "/.local/share/Trash", "Trash", "gio trash --empty"},
        {"/var/log/journal", "Systemd journal", "sudo journalctl --vacuum-size=200M"},
        {"/var/lib/systemd/coredump", "Crash dumps", "safe to delete"},
        {"/var/lib/docker", "Docker", "docker system prune"},
    };
    std::vector<Item> out;
    for (auto& k : known)
        if (Node* n = findPath(root, k.path); n && n->size) out.push_back({k.title, k.hint, n->size, n});
    walk(root, [&](Node* n) {
        if (!n->dir || n->name != "node_modules" || !n->parent || n->size < 50 << 20) return true;
        auto& near = n->parent->kids;  // without a package.json next to it, it belongs to an app, not a project
        if (std::none_of(near.begin(), near.end(), [](Node* k) { return k->name == "package.json"; })) return true;
        long days = (time(nullptr) - n->mtime) / 86400;
        out.push_back({pathOf(n), "unchanged for " + std::to_string(days) + " days, npm install restores it", n->size, n});
        return false;  // nested node_modules are already included
    });
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.size > b.size; });
    return out;
}

// Output of `btrfs filesystem du -s --raw`: Total Exclusive Set_shared Filename
std::vector<Item> parseSnapshots(std::istream& in) {
    std::vector<Item> out;
    for (string line; std::getline(in, line);) {
        std::istringstream ls(line);
        uint64_t all, own;
        string shared, path;
        if (ls >> all >> own >> shared && std::getline(ls >> std::ws, path))
            out.push_back({"Snapshot " + path, "sudo btrfs subvolume delete", own, nullptr});
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.size > b.size; });
    return out;
}

// ---------- map ----------
struct Rect { double x, y, w, h; };

// Squarified treemap: sizes in descending order, the rectangles come out close to squares.
std::vector<Rect> squarify(const std::vector<uint64_t>& sizes, Rect r) {
    std::vector<Rect> out;
    double sum = 0;
    for (auto s : sizes) sum += s;
    if (sum <= 0) return out;
    double scale = r.w * r.h / sum;
    for (size_t i = 0; i < sizes.size();) {
        double side = std::min(r.w, r.h), row = 0, worst = 1e300;
        if (side <= 0) break;
        size_t j = i;
        double biggest = sizes[i] * scale;
        for (; j < sizes.size() && sizes[j] > 0; ++j) {
            double a = sizes[j] * scale, s = row + a;
            double w = std::max(side * side * biggest / (s * s), s * s / (side * side * a));
            if (w > worst) break;
            worst = w;
            row = s;
        }
        if (j == i) break;
        double thick = row / side, pos = 0;
        for (; i < j; ++i) {
            double len = sizes[i] * scale / thick;
            out.push_back(r.w >= r.h ? Rect{r.x, r.y + pos, thick, len} : Rect{r.x + pos, r.y, len, thick});
            pos += len;
        }
        if (r.w >= r.h) { r.x += thick; r.w -= thick; } else { r.y += thick; r.h -= thick; }
    }
    return out;
}

const struct { const char* name; int color, dim; const char* ext; } kinds[] = {
    {"other", 245, 238, ""},
    {"video", 167, 95, " mp4 mkv webm avi mov m4v ts "},
    {"images", 179, 101, " png jpg jpeg webp gif svg psd kra tga dds xcf raw "},
    {"audio", 108, 65, " mp3 flac ogg opus wav m4a bnk wem "},
    {"archives", 137, 94, " zip zst gz xz 7z rar tar bz2 deb rpm iso img qcow2 vdi pak vpk jar asar "},
    {"programs", 74, 66, " so exe dll appimage a o bin wasm pyc node "},
    {"code & text", 140, 60, " c cpp h rs go js ts tsx py qml json html css md txt log xml yaml pdf docx "},
};
constexpr int kindCount = std::size(kinds);

int kindOf(const Node* n) {
    while (n->dir) { if (n->kids.empty()) return 0; n = n->kids[0]; }  // a small folder: goes by the largest thing inside
    auto dot = n->name.rfind('.');
    if (dot == string::npos) return 0;
    string e = " " + n->name.substr(dot + 1) + " ";
    for (char& c : e) c = tolower(static_cast<unsigned char>(c));
    for (int i = 1; i < kindCount; ++i) if (strstr(kinds[i].ext, e.c_str())) return i;
    return 0;
}

// ---------- output ----------
string human(uint64_t b) {
    const char* u[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = b;
    int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; ++i; }
    char s[32];
    snprintf(s, sizeof s, i ? "%.1f %s" : "%.0f %s", v, u[i]);
    return s;
}

// File names can contain anything: control characters and broken UTF-8 become "?".
std::wstring fit(const string& s, int width) {
    std::wstring out;
    std::mbstate_t st{};
    int used = 0;
    for (size_t i = 0; i < s.size();) {
        wchar_t c;
        size_t n = mbrtowc(&c, s.data() + i, s.size() - i, &st);
        if (n == static_cast<size_t>(-1) || n == static_cast<size_t>(-2) || n == 0) { n = 1; c = L'?'; st = {}; }
        int w = wcwidth(c);
        if (w < 0) { w = 1; c = L'?'; }
        i += n;
        if (used + w > width || (used + w == width && i < s.size())) {
            if (used < width) { out += L'…'; ++used; }
            break;
        }
        out += c;
        used += w;
    }
    out.append(std::max(0, width - used), L' ');
    return out;
}

void put(int y, int x, const string& s, int width) {
    if (width > 0) mvaddwstr(y, x, fit(s, width).c_str());
}

int width(const string& s) {
    std::wstring w = fit(s, 9999);  // padded with spaces on the right
    int used = 0;
    for (size_t i = 0, end = w.find_last_not_of(L' ') + 1; i < end; ++i) used += wcwidth(w[i]);
    return used + (s.size() > 1 && s.back() == ' ');
}

string num(uint64_t n) {  // 1234567 -> "1,234,567"
    string s = std::to_string(n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(i, ",");
    return s;
}

string tilde(const string& p) {
    static const string h = homeDir();
    return p == h || p.starts_with(h + "/") ? "~" + p.substr(h.size()) : p;
}

// A pair from the 256-color palette; on a plain console each color falls back to the nearest of eight.
int col(int fg, int bg = -1) {
    static std::map<std::pair<int, int>, int> pairs;
    auto [it, fresh] = pairs.try_emplace({fg, bg}, pairs.size() + 1);
    if (fresh) {
        auto pick = [](int c) {
            if (c < 0 || COLORS >= 256) return c;
            if (c >= 232) return c > 243 ? COLOR_WHITE : COLOR_BLACK;
            c -= 16;
            return (c / 36 > 2 ? COLOR_RED : 0) | (c / 6 % 6 > 2 ? COLOR_GREEN : 0) | (c % 6 > 2 ? COLOR_BLUE : 0);
        };
        init_pair(it->second, pick(fg), pick(bg));
    }
    return COLOR_PAIR(it->second);
}
constexpr int accent = 74, muted = 245, faint = 239, selBg = 237, light = 254, dark = 234;

struct Cells {
    int x, y, w, h;
    bool has(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};
std::vector<std::pair<Cells, Node*>> onMap;  // what was drawn where, inner blocks last: for mouse clicks

void fill(Cells c, int attr) {
    attrset(attr);
    for (int y = c.y; y < c.y + c.h; ++y) mvhline(y, c.x, ' ', c.w);
}

// A folder on the map: a title bar with its name, its contents below. Tiny things are one solid block.
// y is doubled in the math: a terminal cell is about twice as tall as it is wide.
void drawMap(Node* n, Cells c, const Node* sel, bool lit, int depth) {
    if (n->kids.empty() || c.w <= 0 || c.h <= 0) return;
    std::vector<uint64_t> sizes;
    for (Node* k : n->kids) sizes.push_back(k->size);
    auto rects = squarify(sizes, {double(c.x), 2.0 * c.y, double(c.w), 2.0 * c.h});
    for (size_t i = 0; i < rects.size() && rects[i].w * rects[i].h >= 0.5; ++i) {
        Node* k = n->kids[i];
        const Rect& r = rects[i];
        int x = lround(r.x), y = lround(r.y / 2);
        Cells b{x, y, int(lround(r.x + r.w)) - x, int(lround((r.y + r.h) / 2)) - y};
        if (b.w <= 0 || b.h <= 0) continue;
        onMap.push_back({b, k});
        bool on = lit || k == sel;
        const auto& kind = kinds[kindOf(k)];
        int paint = on ? col(dark, kind.color) : col(250, kind.dim);
        fill(b, paint);
        bool titled = k->dir && !k->kids.empty() && depth < 4 && b.w >= 12 && b.h >= 3;
        if (titled) {
            attrset((on ? col(light, 240) : col(250, 236)) | (k == sel ? A_BOLD : 0));
            string size = human(k->size), name = k->name;
            // nearly everything is in one subfolder: a single "a/b/c" title instead of three
            Node* in = k;
            while (in->kids[0]->dir && !in->kids[0]->kids.empty() && in->kids[0]->size >= in->size * 0.95 && in->kids[0] != sel) {
                in = in->kids[0];
                name += "/" + in->name;
            }
            bool both = b.w >= width(name) + width(size) + 4;
            put(b.y, b.x, " " + name, b.w);
            if (both) put(b.y, b.x + b.w - width(size) - 1, size, width(size));
            drawMap(in, {b.x, b.y + 1, b.w, b.h - 1}, sel, on, depth + 1);
        } else if (k->dir && b.w * b.h >= 24) {
            drawMap(k, b, sel, on, depth + 1);
        } else if (b.w >= 8) {
            put(b.y, b.x, " " + k->name, b.w - 1);
        }
        attrset(col(dark));  // a gap between neighbors
        if (b.x > c.x && b.w >= 3) for (int j = 0; j < b.h; ++j) {
            attrset(on ? col(dark, kind.color) : col(dark, kind.dim));
            if (j > 0 || !titled) mvaddwstr(b.y + j, b.x, L"▏");
        }
    }
    attrset(0);
}

// What a folder is, in plain words
string describe(const Node* n) {
    const struct { string path, text; } known[] = {
        {"/home", "users' personal files"}, {"/usr", "installed programs, managed by pacman"},
        {"/var", "caches, logs and service data"}, {"/opt", "large third-party programs"},
        {"/boot", "kernel and boot loader, leave alone"}, {"/etc", "system settings"}, {"/root", "the administrator's folder"},
        {"/srv", "server data"}, {"/mnt", "other drives are mounted here"},
        {"/var/cache", "service caches, pacman's is usually the largest"}, {"/var/lib", "service databases, don't delete by hand"},
        {"/var/log", "system logs"},
        {"~", "your home folder"}, {"~/.cache", "temporary app files, recreated when needed"},
        {"~/.config", "app settings"}, {"~/.local", "app data, including Steam games"},
        {"~/.local/share/Steam", "Steam and its games, best removed from Steam itself"},
        {"~/.var", "data of Flatpak apps"}, {"~/.local/share/Trash", "trash"},
    };
    string p = tilde(pathOf(n));
    for (auto& k : known) if (p == k.path) return k.text;
    if (n->name == "node_modules") return "project libraries, npm install restores them";
    if (n->name == ".git") return "project history, don't delete";
    return n->dir ? "" : kinds[kindOf(n)].name;
}

struct App {
    Node* root;
    Node* cur;
    uint64_t denied;
    int tab = 0;
    size_t sel[3]{}, top[3]{};
    std::vector<Node*> files;
    std::vector<Item> items;
    string note;
    std::vector<string> snaps;
    Cells list{};                  // where the list and the tabs were drawn
    Cells tabAt[3]{};

    size_t count() const { return tab == 0 ? cur->kids.size() : tab == 1 ? files.size() : items.size(); }
    Node* selected() const {
        if (sel[tab] >= count()) return nullptr;
        return tab == 0 ? cur->kids[sel[0]] : tab == 1 ? files[sel[1]] : items[sel[2]].node;
    }

    void draw() {
        erase();
        onMap.clear();
        list = {};
        int H, W;
        getmaxyx(stdscr, H, W);
        if (H < 14 || W < 60) { put(0, 0, "Window too small, need 60×14", W); refresh(); return; }
        header(W);

        // Wide window: map on the right. Narrow: map below. "Clean up" takes the whole window.
        bool map = tab != 2, side = map && W >= 110;
        int listW = side ? W * 9 / 20 : W, bottom = H - 3;
        int mapY = side ? 3 : 4 + (bottom - 4) / 2, listH = (map && !side ? mapY - 1 : bottom) - 4;
        attrset(col(muted));
        put(3, 0, tab == 2 ? "       Size  What it is" : "       Size   Share              Name", listW);
        if (tab == 2) put(3, W / 2 + 2, "How to free it", W / 2 - 2);

        list = {0, 4, listW, listH};
        size_t &s = sel[tab], &t = top[tab], n = count();
        s = n ? std::min(s, n - 1) : 0;
        t = std::min(t, s);
        if (s >= t + listH) t = s - listH + 1;
        for (int i = 0; i < listH && t + i < n; ++i) row(4 + i, t + i, listW);
        if (!n) { attrset(col(muted)); put(4, 5, tab == 2 ? "Nothing to clean up here" : "Empty folder", listW - 5); }

        if (map) {
            int x = side ? listW + 2 : 0;
            drawMap(tab == 0 ? cur : root, {x, mapY, W - x, bottom - 1 - mapY}, selected(), false, 0);
            legend(bottom - 1, x, W);
        }
        footer(H, W);
        attrset(0);
        refresh();
    }

    void header(int W) {
        const char* tabs[] = {" 1 Folders ", " 2 Large files ", " 3 Clean up "};
        int x = 0;
        for (int i = 0; i < 3; ++i) {
            attrset(i == tab ? col(dark, accent) | A_BOLD : col(muted, selBg));
            put(0, x, tabs[i], width(tabs[i]));
            tabAt[i] = {x, 0, width(tabs[i]), 1};
            x += width(tabs[i]) + 1;
        }
        struct statvfs v;
        if (statvfs(root->name.c_str(), &v) == 0 && v.f_blocks && W - x > 50) {
            uint64_t all = v.f_blocks * v.f_frsize, left = v.f_bavail * v.f_frsize;
            double used = 1 - double(left) / all;
            string text = human(left) + " free of " + human(all);
            int tx = W - width(text) - 1;
            attrset(0);
            put(0, tx, text, width(text));
            if (tx - 14 > x) bar(0, tx - 13, 12, used, used > 0.9 ? 167 : used > 0.75 ? 179 : 108, -1);
        }
        string title = tab == 0 ? tilde(pathOf(cur)) : tab == 1 ? "Largest files" : "What you can clean up";
        attrset(A_BOLD);
        put(2, 1, title, W - 1);
        attrset(col(muted));
        int tw = width(title) + 3;
        Node* about = tab == 0 ? cur : root;
        if (tab != 2) put(2, tw, human(about->size) + ", " + num(about->files) + " files", W - tw);
        else put(2, tw, "disktree itself never deletes anything", W - tw);
    }

    static void bar(int y, int x, int w, double part, int color, int bg) {
        int full = lround(std::clamp(part, 0.0, 1.0) * w);
        if (part > 0.005) full = std::max(full, 1);
        for (int i = 0; i < w; ++i) {
            attrset(col(i < full ? color : faint, bg));
            mvaddwstr(y, x + i, L"━");
        }
    }

    void row(int y, size_t i, int W) {
        Node* n = tab == 2 ? items[i].node : tab == 0 ? cur->kids[i] : files[i];
        uint64_t size = tab == 2 ? items[i].size : n->size;
        bool on = i == sel[tab];
        int bg = on ? selBg : -1;
        fill({0, y, W, 1}, on ? col(light, bg) : 0);
        attrset(col(accent, bg));
        if (on) mvaddwstr(y, 0, L"▌");
        string h = size || n ? human(size) : "?";
        attrset((size >= 10ull << 30 ? col(179, bg) : on ? col(light, bg) : 0) | (size >= 1ull << 30 ? A_BOLD : 0));
        put(y, 11 - std::min(10, width(h)), h, std::min(10, width(h)));
        if (tab == 2) {
            attrset(on ? col(light, bg) | A_BOLD : 0);
            put(y, 13, tilde(items[i].title), W / 2 - 12);
            attrset(col(on ? light : muted, bg));
            put(y, W / 2 + 2, items[i].hint, W - W / 2 - 3);
            return;
        }
        double part = double(size) / std::max<uint64_t>(1, tab == 0 ? cur->size : root->size);
        char pct[16];
        snprintf(pct, sizeof pct, part >= 0.0995 ? "%4.0f%%" : "%4.1f%%", part * 100);
        attrset(col(on ? light : muted, bg));
        put(y, 14, size ? pct : "", 5);
        bar(y, 21, 10, part, accent, bg);
        attrset(col(kinds[kindOf(n)].color, bg));
        if (!n->dir) mvaddwstr(y, 33, L"■");
        attrset((on ? col(light, bg) : 0) | (n->dir ? A_BOLD : 0));
        int nw = std::min(width(n->name) + n->dir, W - 36);
        put(y, 35, n->name + (n->dir ? "/" : ""), nw);
        if (tab == 1 && W - 37 - nw > 6) {
            attrset(col(on ? light : muted, bg));
            put(y, 37 + nw, tilde(pathOf(n->parent)), W - 38 - nw);
        }
    }

    static void legend(int y, int x, int W) {
        for (auto& k : kinds) {
            int w = width(k.name);
            if (x + w + 3 > W) break;
            attrset(col(k.color));
            mvaddwstr(y, x, L"■");
            attrset(col(muted));
            put(y, x + 2, k.name, w);
            x += w + 4;
        }
    }

    void footer(int H, int W) {
        string line = note;
        if (Node* n = selected(); line.empty() && n) {
            line = tilde(pathOf(n)) + (n->dir ? "   " + num(n->files) + " files" : "");
            if (string d = describe(n); !d.empty()) line += "   " + d;
        }
        attrset(note.empty() ? 0 : col(179));
        put(H - 2, 1, line, W - 1);

        const std::pair<const char*, const char*> keys[] = {
            {"↑↓", "select"}, {"→", tab == 0 ? "open" : "show in folders"}, {"←", "back"},
            {"1 2 3", "tabs"}, {"s", "measure snapshots"}, {"q", "quit"}, {"mouse", "works too"}};
        int x = 1;
        for (auto& [key, what] : keys) {
            if (tab != 0 && !strcmp(key, "←")) continue;
            if (!strcmp(key, "s") && (tab != 2 || snaps.empty())) continue;
            int kw = width(key) + 2, ww = width(what);
            if (x + kw + ww + 1 > W) break;
            attrset(col(light, faint));
            put(H - 1, x, string(" ") + key + " ", kw);
            attrset(col(muted));
            put(H - 1, x + kw + 1, what, ww);
            x += kw + ww + 3;
        }
        if (denied) {
            string d = num(denied) + " folders not readable, use sudo to see them";
            attrset(col(muted));
            if (x + width(d) + 2 < W) put(H - 1, W - width(d) - 1, d, width(d));
        }
    }

    void open(Node* n) {  // show a folder, or a file inside its folder
        Node* d = n->dir ? n : n->parent;
        tab = 0;
        cur = d;
        sel[0] = top[0] = 0;
        if (d != n) sel[0] = std::find(d->kids.begin(), d->kids.end(), n) - d->kids.begin();
    }

    void up() {
        if (tab != 0 || !cur->parent) return;
        Node* was = cur;
        open(cur->parent);
        sel[0] = std::find(cur->kids.begin(), cur->kids.end(), was) - cur->kids.begin();
    }

    void measureSnapshots() {
        tab = 2;
        if (snaps.empty()) { note = geteuid() ? "No snapshots visible. Use sudo to see the system ones." : "No snapshots."; return; }
        note = "Measuring snapshots (" + std::to_string(snaps.size()) + "), this can take a few minutes…";
        draw();
        string cmd = "/usr/bin/btrfs filesystem du -s --raw --", text;
        for (const string& p : snaps) cmd += " " + shellQuote(p);
        if (FILE* p = popen((cmd + " 2>/dev/null").c_str(), "r")) {
            char buf[4096];
            while (size_t n = fread(buf, 1, sizeof buf, p)) text.append(buf, n);
            pclose(p);
        }
        std::istringstream in(text);
        auto found = parseSnapshots(in);
        note = found.empty() ? "btrfs could not measure the snapshots, try sudo."
                             : "Space shared by several snapshots is not included. Delete snapper snapshots with sudo snapper delete.";
        std::erase_if(items, [](auto& i) { return !i.node; });
        items.insert(items.begin(), found.begin(), found.end());
        std::stable_sort(items.begin(), items.end(), [](auto& a, auto& b) { return a.size > b.size; });
        sel[2] = top[2] = 0;
    }

    void enter() {
        Node* k = selected();
        if (!k) return;
        if (k->dir || tab != 0) open(k); else launch(k);
    }

    void launch(Node* n) {  // a file, in its default program
        string p = pathOf(n);
        if (geteuid() == 0) note = "Files are not opened as root. Run disktree without sudo for that.";
        else if (access(p.c_str(), R_OK) != 0) note = "Cannot open " + n->name + ": " + strerror(errno);
        else if (system(("command -v xdg-open >/dev/null && setsid -f xdg-open " + shellQuote(p) + " </dev/null >/dev/null 2>&1").c_str()) != 0)
            note = "Cannot open files: xdg-open is missing (package xdg-utils).";
        else note = "Opening " + n->name + "…";
    }

    void step(int d) {
        long last = static_cast<long>(count()) - 1;
        sel[tab] = std::clamp(static_cast<long>(sel[tab]) + d, 0L, std::max(0L, last));
    }

    // Left button: select, on the selected item: open. Right: back. Wheel: scroll.
    void mouse() {
        MEVENT e;
        if (getmouse(&e) != OK) return;
        if (e.bstate & BUTTON4_PRESSED) return step(-3);
        if (e.bstate & BUTTON5_PRESSED) return step(3);
        if (e.bstate & BUTTON3_PRESSED) return up();
        if (!(e.bstate & BUTTON1_PRESSED)) return;
        for (int i = 0; i < 3; ++i) if (tabAt[i].has(e.x, e.y)) { tab = i; return; }
        if (list.has(e.x, e.y)) {
            size_t i = top[tab] + e.y - list.y;
            if (i < count()) pick(i);
            return;
        }
        auto hit = std::find_if(onMap.rbegin(), onMap.rend(), [&](auto& m) { return m.first.has(e.x, e.y); });
        if (hit == onMap.rend()) return;
        Node* n = hit->second;
        if (tab == 0) while (n->parent != cur) n = n->parent;  // the list shows only the current folder
        auto& from = tab == 0 ? cur->kids : files;
        auto it = std::find(from.begin(), from.end(), n);
        if (it != from.end()) pick(it - from.begin()); else open(n);
    }

    void pick(size_t i) {
        if (sel[tab] == i) enter(); else sel[tab] = i;
    }

    void loop() {
        for (;;) {
            draw();
            int c = getch();
            if (c != KEY_RESIZE) note.clear();
            switch (c) {
                case 'q': return;
                case KEY_MOUSE: mouse(); break;
                case KEY_UP: case 'k': step(-1); break;
                case KEY_DOWN: case 'j': step(1); break;
                case KEY_PPAGE: step(-10); break;
                case KEY_NPAGE: step(10); break;
                case KEY_HOME: sel[tab] = 0; break;
                case KEY_END: step(INT_MAX); break;
                case KEY_RIGHT: case '\n': case KEY_ENTER: case 'l': enter(); break;
                case KEY_LEFT: case KEY_BACKSPACE: case 127: case 'h': up(); break;
                case '1': case '2': case '3': tab = c - '1'; break;
                case '\t': tab = (tab + 1) % 3; break;
                case 's': measureSnapshots(); break;
            }
        }
    }
};

#ifndef DISKTREE_TEST
int main(int argc, char** argv) {
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");
    std::error_code ec;
    string start = std::filesystem::canonical(argc > 1 ? argv[1] : "/", ec);
    if (ec || !std::filesystem::is_directory(start, ec)) {
        fprintf(stderr, "disktree: no such folder: %s\n", argv[1]);
        return 1;
    }
    if (!isatty(0) || !isatty(1)) { fprintf(stderr, "disktree: needs a terminal\n"); return 1; }

    Node* root = new Node{start, nullptr, 0, 0, true, 0, {}};
    Scanner sc;
    std::thread th([&] { sc.run(root); });
    while (!sc.done) {
        printf("\rScanning %s: %lu files ", start.c_str(), static_cast<unsigned long>(sc.files));
        fflush(stdout);
        usleep(100000);
    }
    th.join();

    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    mouseinterval(0);  // report a press at once instead of waiting for a double click
    mousemask(BUTTON1_PRESSED | BUTTON3_PRESSED | BUTTON4_PRESSED | BUTTON5_PRESSED, nullptr);
    start_color();
    use_default_colors();
    App app{root, root, sc.denied, 0, {}, {}, biggestFiles(root, 1000), cleanup(root), "", sc.snapshots};
    if (!sc.snapshots.empty())
        app.items.insert(app.items.begin(), {"Snapshots found: " + std::to_string(sc.snapshots.size()), "press s to measure", 0, nullptr});
    app.loop();
    endwin();
    _exit(0);  // no need to free a million nodes, the system reclaims them
}
#endif
