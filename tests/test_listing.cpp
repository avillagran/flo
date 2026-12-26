// Listing, item counts, live reload, search.
#include "harness.h"

#include "core/event_queue.h"
#include "core/fsutil.h"
#include "core/lister.h"
#include "core/process.h"
#include "core/row_index.h"
#include "core/xdg.h"
#include "core/search.h"
#include "core/watcher.h"
#include "platform/platform.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>
#include <set>
#include <fcntl.h>
#include <gio/gio.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace flo;
using namespace flo_test;

static bool pump_until(EventQueue &q, const std::function<bool()> &done, int ms = 5000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > end)
            return false;
        q.wait(50);
        q.dispatch();
    }
    return true;
}

TEST(list_folder_entries_types_and_links) {
    const std::string d = private_dir("list");
    write_file(d + "/b.txt", "hello");
    write_file(d + "/A.jpg", "");
    write_file(d + "/.hidden", "x");
    write_file(d + "/noext", "%PDF-1.4\n%binary");
    ::mkdir((d + "/sub").c_str(), 0700);
    CHECK(::symlink("sub", (d + "/linkdir").c_str()) == 0);
    CHECK(::symlink("missing", (d + "/broken").c_str()) == 0);
    ListOptions opt;
    Listing l = list_folder(d, opt);
    CHECK(l.error.empty());
    std::string names;
    for (auto &e : l.entries)
        names += e.name + ",";
    CHECK_EQ(names, std::string("linkdir,sub,A.jpg,b.txt,broken,noext,"));
    const Entry &linkdir = l.entries[0];
    CHECK(linkdir.is_dir && linkdir.is_link && linkdir.link_target == "sub");
    const Entry &b = l.entries[3];
    CHECK_EQ(std::string(b.mime), std::string("text/plain"));
    CHECK_EQ(b.size, static_cast<int64_t>(5));
    CHECK(l.entries[4].broken_link);
    CHECK_EQ(std::string(l.entries[5].mime), std::string("application/pdf")); // sniffed
    CHECK(l.entries[5].kind == Kind::Pdf);
    CHECK_EQ(l.path_of(3), d + "/b.txt");
    opt.show_hidden = true;
    CHECK_EQ(list_folder(d, opt).entries.size(), static_cast<std::size_t>(7));
    Listing missing = list_folder(d + "/nope", opt);
    CHECK_EQ(missing.error, std::string("This folder no longer exists."));
    CHECK_EQ(count_items(d, false), 6);
    CHECK_EQ(count_items(d, true), 7);
}

TEST(lister_async_and_counts) {
    const std::string d = private_dir("lister");
    ::mkdir((d + "/f1").c_str(), 0700);
    ::mkdir((d + "/f2").c_str(), 0700);
    write_file(d + "/f1/x", "");
    write_file(d + "/f1/y", "");
    EventQueue q;
    Lister lister(q);
    ListingPtr result;
    lister.list(d, {}, [&](ListingPtr l) {
        if (l->complete)
            result = l;
    });
    CHECK(pump_until(q, [&] { return result != nullptr; }));
    CHECK(result && result->entries.size() == 2);
    std::vector<FolderSummary> counts;
    lister.count_items({d + "/f1", d + "/f2", d + "/gone"}, false,
                       [&](std::vector<FolderSummary> b) { counts.insert(counts.end(), b.begin(), b.end()); });
    CHECK(pump_until(q, [&] { return counts.size() == 3; }));
    CHECK(counts.size() == 3 && counts[0].count == 2 && counts[1].count == 0 && counts[2].count == -1);
    CHECK(counts.size() == 3 && counts[0].folder == d + "/f1" && counts[0].peek.empty());
    // A newer request overtakes an older one: only the newer is delivered.
    int delivered = 0;
    std::string last;
    lister.list(d + "/f1", {}, [&](ListingPtr l) { ++delivered; last = l->folder; });
    lister.list(d + "/f2", {}, [&](ListingPtr l) { ++delivered; last = l->folder; });
    CHECK(pump_until(q, [&] { return last == d + "/f2"; }));
    q.wait(100);
    q.dispatch();
    CHECK_EQ(delivered, 1);
}

TEST(folder_summary_peeks_first_two_pictures) {
    const std::string d = private_dir("peek");
    write_file(d + "/IMG_10.jpg", "x");
    write_file(d + "/IMG_9.JPG", "x");
    write_file(d + "/IMG_2.png", "x");
    write_file(d + "/notes.txt", "x");
    write_file(d + "/.hidden.jpg", "x");
    write_file(d + "/empty.jpg", "");
    ::mkdir((d + "/album.jpg").c_str(), 0700); // a folder named like a picture
    CHECK(::symlink("IMG_10.jpg", (d + "/a-link.webp").c_str()) == 0);
    CHECK(::symlink("missing.jpg", (d + "/broken.gif").c_str()) == 0);
    FolderSummary s = summarize_folder(d, false);
    CHECK_EQ(s.count, 8);
    CHECK_EQ(s.peek.size(), std::size_t(2));
    // Natural order: a-link.webp (a link to a picture is fine), IMG_2, IMG_9, IMG_10.
    CHECK(s.peek.size() == 2 && s.peek[0].name == "a-link.webp" && s.peek[1].name == "IMG_2.png");
    CHECK(s.peek.size() == 2 && s.peek[1].size == 1 && s.peek[1].mtime_ns > 0);
    // The broken link and the folder never make it; with no room left the
    // empty file (skipped) doesn't take a slot from a real picture either.
    FolderSummary all = summarize_folder(d, true, 8);
    CHECK_EQ(all.count, 9);
    for (const auto &e : all.peek)
        CHECK(e.name != "broken.gif" && e.name != "album.jpg" && e.name != "empty.jpg");
    CHECK_EQ(all.peek.size(), std::size_t(5)); // .hidden, a-link, IMG_2, IMG_9, IMG_10
    CHECK_EQ(summarize_folder(d, false, 0).peek.size(), std::size_t(0));
    CHECK_EQ(summarize_folder(d + "/nope", false).count, -1);
    CHECK(is_peek_picture("a.HEIC") && is_peek_picture("b.jxl") && !is_peek_picture("c.jpgx") &&
          !is_peek_picture(".jpg") && !is_peek_picture("d.txt"));
}

TEST(listing_cache_is_bounded_and_moves) {
    auto listing = [](int n) {
        CachedListing l;
        for (int i = 0; i < n; ++i) {
            Entry e;
            e.name = "f" + std::to_string(i);
            l.entries.push_back(e);
        }
        return l;
    };
    ListingCache c(3, 100);
    const std::string a = ListingCache::key("/a", false, SortMode::Name);
    CHECK(a != ListingCache::key("/a", true, SortMode::Name));
    CHECK(a != ListingCache::key("/a", false, SortMode::Size));
    c.put(a, listing(10));
    c.put("b", listing(10));
    c.put("c", listing(10));
    CHECK_EQ(c.listings(), std::size_t(3));
    CHECK_EQ(c.entries(), std::size_t(30));
    c.put("d", listing(10)); // over three listings: the oldest (a) goes
    CHECK(!c.contains(a) && c.contains("d"));
    CachedListing out;
    CHECK(c.take("b", out));
    CHECK_EQ(out.entries.size(), std::size_t(10));
    CHECK(!c.contains("b")); // moved out, never held twice
    CHECK_EQ(c.entries(), std::size_t(20));
    CHECK(!c.take("b", out));
    c.put("big", listing(51)); // over half the entry budget: not kept
    CHECK(!c.contains("big"));
    CachedListing peeked = listing(40);
    peeked.peeks["/x/sub"] = listing(2).entries;
    c.put("e", std::move(peeked));
    c.put("f", listing(45)); // 10 + 42 + 45 > 100 → the oldest go
    CHECK(c.entries() <= 100);
    CHECK(c.contains("f"));
    c.clear();
    CHECK_EQ(c.entries(), std::size_t(0));
    std::vector<Entry> x = listing(3).entries, y = x;
    CHECK(same_listing(x, y));
    y[1].mtime_ns = 5;
    CHECK(!same_listing(x, y));
    y.pop_back();
    CHECK(!same_listing(x, y));
}

TEST(search_uses_plocate_then_walks_for_the_rest) {
    if (flo::xdg::find_program("plocate").empty() || flo::xdg::find_program("updatedb").empty()) {
        std::printf("     (plocate not installed: skipped)\n");
        return;
    }
    const std::string top = private_dir("locate");
    const std::string root = top + "/root";
    ::mkdir(root.c_str(), 0700);
    ::mkdir((root + "/a").c_str(), 0700);
    ::mkdir((root + "/a/b").c_str(), 0700);
    ::mkdir((root + "/.hid").c_str(), 0700);
    write_file(root + "/a/b/Holiday.JPG", "x");
    write_file(root + "/hol.txt", "x");
    write_file(root + "/.hid/hol2.txt", "x");
    write_file(root + "/a/holder", "x");
    write_file(top + "/holiday-outside.txt", "x"); // beside the folder searched, not in it
    CHECK(::symlink("a", (root + "/linked").c_str()) == 0); // inside the fixture
    // A private database of the fixture only (never the system's).
    const std::string db = top + "/plocate.db";
    ProcessResult u = run_process({"updatedb", "-l", "0", "--prune-bind-mounts", "no", "-U", top, "-o", db});
    CHECK(u.ok());
    // After the database was made: one file renamed away, one new file.
    CHECK(::rename((root + "/hol.txt").c_str(), (root + "/renamed.dat").c_str()) == 0);
    write_file(root + "/a/new-holiday.png", "x");

    SearchOptions o;
    o.locate_db = db;
    std::vector<Entry> got;
    std::unordered_set<std::string> found;
    CHECK(search_locate(root, "HOL", o, nullptr, got, found));
    std::vector<std::string> names;
    for (const auto &e : got)
        names.push_back(e.name);
    // Nearest first; the renamed file, the hidden one, the new one (not in
    // the database yet) and the one beside the folder are left out.
    CHECK_EQ(names.size(), std::size_t(2));
    CHECK(names.size() == 2 && names[0] == "a/holder" && names[1] == "a/b/Holiday.JPG");
    CHECK(found.count("a/holder") == 1);
    o.show_hidden = true;
    got.clear();
    found.clear();
    CHECK(search_locate(root, "hol", o, nullptr, got, found));
    CHECK(found.count(".hid/hol2.txt") == 1);
    // No database: plocate is not used and the walk does it all.
    SearchOptions none;
    none.locate_db = top + "/missing.db";
    got.clear();
    CHECK(!search_locate(root, "hol", none, nullptr, got, found));
    none.locate_program = "";
    CHECK(!search_locate(root, "hol", none, nullptr, got, found));

    // The Searcher: plocate's matches, then the walk's new ones, no repeats.
    ::setenv("FLO_PLOCATE_DB", db.c_str(), 1);
    EventQueue q;
    Searcher searcher(q);
    std::vector<std::string> all;
    bool done = false;
    SearchStats stats;
    searcher.start(root, "hol", SearchOptions{},
                   [&](std::vector<Entry> &&b) {
                       for (auto &e : b)
                           all.push_back(e.name);
                   },
                   [&](const SearchStats &st) {
                       stats = st;
                       done = true;
                   });
    CHECK(pump_until(q, [&] { return done; }));
    ::unsetenv("FLO_PLOCATE_DB");
    std::set<std::string> uniq(all.begin(), all.end());
    CHECK_EQ(all.size(), uniq.size());
    CHECK_EQ(stats.located, std::size_t(2));
    CHECK_EQ(stats.matches, std::size_t(3));
    CHECK(uniq.count("a/new-holiday.png") == 1 && uniq.count("a/holder") == 1 && uniq.count("a/b/Holiday.JPG") == 1);
    CHECK(all.size() >= 2 && (all[0] == "a/holder" || all[1] == "a/holder")); // plocate's come first
}

TEST(locate_pattern_escapes) {
    CHECK_EQ(locate_pattern("/home/me/My (old) files", "a.b+"),
             std::string("^/home/me/My \\(old\\) files/(.*/)?[^/]*a\\.b\\+[^/]*$"));
    // Globs match the whole last component.
    CHECK_EQ(locate_pattern("/v", "*.mp4"), std::string("^/v/(.*/)?[^/]*\\.mp4$"));
    CHECK_EQ(locate_pattern("/v", "a?[!0-9].[mM]*"), std::string("^/v/(.*/)?a[^/][^0-9]\\.[mM][^/]*$"));
    CHECK_EQ(locate_pattern("/v", "a[b"), std::string("^/v/(.*/)?a\\[b$"));
    CHECK_EQ(locate_pattern("/", "x"), std::string("^/(.*/)?[^/]*x[^/]*$"));
}

TEST(listing_50k_entries_under_a_second) {
    const std::string d = private_dir("big");
    for (int i = 0; i < 50000; ++i) {
        char name[32];
        std::snprintf(name, sizeof name, "/file %d.txt", i);
        const int fd = ::open((d + name).c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
        ::close(fd);
    }
    const auto t0 = std::chrono::steady_clock::now();
    int progress = 0;
    Listing l = list_folder(d, {}, nullptr, [&](const Listing &) { ++progress; });
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("     50k listing: %lld ms, %d progressive snapshots\n", static_cast<long long>(ms), progress);
    CHECK_EQ(l.entries.size(), static_cast<std::size_t>(50000));
    CHECK_EQ(l.entries[2].name, std::string("file 2.txt"));
    CHECK(ms < 1000);
}

TEST(watcher_debounces_changes) {
    const std::string d = private_dir("watch");
    EventQueue q;
    Watcher w(q, 100);
    int changes = 0;
    const int id = w.watch_folder(d, [&] { ++changes; });
    CHECK(id > 0);
    for (int i = 0; i < 20; ++i)
        write_file(d + "/f" + std::to_string(i), "x");
    CHECK(pump_until(q, [&] { return changes > 0; }, 3000));
    q.wait(400);
    q.dispatch();
    CHECK_EQ(changes, 1);
    // A watched file is seen when replaced (rename over it).
    int file_changes = 0;
    write_file(d + "/watched.xbel", "a");
    w.watch_file(d + "/watched.xbel", [&] { ++file_changes; });
    CHECK(atomic_write_file(d + "/watched.xbel", "b", 0600));
    CHECK(pump_until(q, [&] { return file_changes > 0; }, 3000));
    w.unwatch(id);
}

TEST(search_takes_glob_queries) {
    const std::string d = private_dir("search-glob");
    ::mkdir((d + "/Videos").c_str(), 0700);
    write_file(d + "/Videos/clip.MP4", "");
    write_file(d + "/Videos/clip.mp4.part", "");
    write_file(d + "/notes-mp4.txt", "");
    write_file(d + "/talk.mp4", "");
    CHECK(query_is_glob("*.mp4") && !query_is_glob("mp4"));
    CHECK(query_matches("*.mp4", "clip.MP4") && !query_matches("*.mp4", "clip.mp4.part"));
    CHECK(query_matches("mp4", "notes-mp4.txt"));
    std::set<std::string> found;
    SearchOptions opt;
    search_walk(d, "*.mp4", opt, nullptr, [&](std::vector<Entry> &&b) {
        for (auto &e : b)
            found.insert(e.name);
    });
    CHECK(found == std::set<std::string>({"talk.mp4", "Videos/clip.MP4"}));
}

TEST(search_walks_breadth_first_without_following_links) {
    const std::string d = private_dir("search");
    ::mkdir((d + "/a").c_str(), 0700);
    ::mkdir((d + "/a/deep").c_str(), 0700);
    ::mkdir((d + "/outside").c_str(), 0700);
    ::mkdir((d + "/root").c_str(), 0700);
    write_file(d + "/root/Report.txt", "");
    ::mkdir((d + "/root/a").c_str(), 0700);
    write_file(d + "/root/a/report-2.txt", "");
    ::mkdir((d + "/root/a/b").c_str(), 0700);
    write_file(d + "/root/a/b/old report", "");
    write_file(d + "/root/.report-hidden", "");
    write_file(d + "/outside/report-outside", "");
    // A symlinked folder inside the root points elsewhere in the fixture.
    CHECK(::symlink((d + "/outside").c_str(), (d + "/root/link-report").c_str()) == 0);
    std::vector<std::string> found;
    SearchOptions opt;
    const SearchStats st = search_walk(d + "/root", "REPORT", opt, nullptr, [&](std::vector<Entry> &&b) {
        for (auto &e : b)
            found.push_back(e.name);
    });
    const std::vector<std::string> want{"Report.txt", "link-report", "a/report-2.txt", "a/b/old report"};
    std::set<std::string> first_level(found.begin(), found.begin() + std::min<std::size_t>(2, found.size()));
    CHECK_EQ(found.size(), static_cast<std::size_t>(4));
    CHECK(first_level.count("Report.txt") && first_level.count("link-report"));
    CHECK(found.size() == 4 && found[2] == "a/report-2.txt" && found[3] == "a/b/old report");
    CHECK(!st.truncated && !st.cancelled);
    opt.limit = 1;
    found.clear();
    CHECK(search_walk(d + "/root", "report", opt, nullptr, [&](std::vector<Entry> &&b) {
              for (auto &e : b) found.push_back(e.name);
          }).truncated);
    CHECK_EQ(found.size(), static_cast<std::size_t>(1));
    opt.limit = 100;
    opt.show_hidden = true;
    found.clear();
    search_walk(d + "/root", "report", opt, nullptr, [&](std::vector<Entry> &&b) {
        for (auto &e : b) found.push_back(e.name);
    });
    CHECK_EQ(found.size(), static_cast<std::size_t>(5));
    // Async, cancellable.
    EventQueue q;
    Searcher s(q);
    bool done = false;
    std::size_t n = 0;
    s.start(d + "/root", "report", {}, [&](std::vector<Entry> &&b) { n += b.size(); },
            [&](const SearchStats &) { done = true; });
    CHECK(pump_until(q, [&] { return done; }));
    CHECK_EQ(n, static_cast<std::size_t>(4));
    // Follow-up query reuses the session-scoped index, then close_session() drops it.
    done = false;
    n = 0;
    s.start(d + "/root", "*.txt", {}, [&](std::vector<Entry> &&b) { n += b.size(); },
            [&](const SearchStats &) { done = true; });
    CHECK(pump_until(q, [&] { return done; }));
    CHECK_EQ(n, static_cast<std::size_t>(2));
    s.close_session();
}

TEST(search_index_builds_and_queries_compactly) {
    const std::string d = private_dir("search-index");
    ::mkdir((d + "/root").c_str(), 0700);
    ::mkdir((d + "/root/a").c_str(), 0700);
    ::mkdir((d + "/root/a/b").c_str(), 0700);
    ::mkdir((d + "/root/.secret").c_str(), 0700);
    ::mkdir((d + "/outside").c_str(), 0700);
    write_file(d + "/root/Alpha.txt", "1");
    write_file(d + "/root/a/beta_report.pdf", "2");
    write_file(d + "/root/a/b/gamma_report.svg", "3");
    write_file(d + "/root/.secret/hidden_report.txt", "4");
    write_file(d + "/outside/outside_report.txt", "5");
    CHECK(::symlink((d + "/outside").c_str(), (d + "/root/ext_link").c_str()) == 0);

    SearchIndex idx;
    std::vector<std::string> initial_hits;
    const SearchStats b = idx.build(d + "/root", false, nullptr, "REPORT", 100, [&](std::vector<Entry> &&batch) {
        for (const auto &e : batch)
            initial_hits.push_back(e.name);
    });
    CHECK(idx.ready());
    CHECK(!b.cancelled);
    CHECK_EQ(b.matches, std::size_t(2));
    CHECK(idx.entry_count() >= std::size_t(6));
    CHECK(idx.memory_bytes() > 0);

    std::vector<std::string> q1;
    const SearchStats s1 = idx.query("report", 100, nullptr, [&](std::vector<Entry> &&batch) {
        for (const auto &e : batch)
            q1.push_back(e.name);
    });
    CHECK_EQ(s1.matches, std::size_t(2));
    CHECK(q1.size() == 2 && q1[0] == "a/beta_report.pdf" && q1[1] == "a/b/gamma_report.svg");

    std::vector<std::string> q2;
    const SearchStats s2 = idx.query("*.svg", 100, nullptr, [&](std::vector<Entry> &&batch) {
        for (const auto &e : batch)
            q2.push_back(e.name);
    });
    CHECK_EQ(s2.matches, std::size_t(1));
    CHECK(q2.size() == 1 && q2[0] == "a/b/gamma_report.svg");
}

// Files' sort directions (listing.rs sort): Z→A by name, smallest first,
// types reversed with names still A→Z; folders stay first.
TEST(sort_directions_follow_files) {
    auto mk = [](const char *name, bool dir, uint64_t size) {
        Entry e;
        e.name = name;
        e.is_dir = dir;
        e.size = size;
        e.kind = dir ? Kind::Folder : std::string(name).find(".png") != std::string::npos ? Kind::Image : Kind::Text;
        return e;
    };
    std::vector<Entry> v = {mk("b.txt", false, 30), mk("a.png", false, 10), mk("zdir", true, 0),
                            mk("c.png", false, 20), mk("adir", true, 0)};
    auto names = [&] {
        std::string out;
        for (const auto &e : v)
            out += e.name + ",";
        return out;
    };
    sort_entries(v, SortMode::NameDesc);
    CHECK_EQ(names(), std::string("zdir,adir,c.png,b.txt,a.png,"));
    sort_entries(v, SortMode::SizeAsc);
    CHECK_EQ(names(), std::string("adir,zdir,a.png,c.png,b.txt,"));
    sort_entries(v, SortMode::Size);
    CHECK_EQ(names(), std::string("adir,zdir,b.txt,c.png,a.png,"));
    sort_entries(v, SortMode::Kind);
    const std::string kind = names();
    sort_entries(v, SortMode::KindDesc);
    CHECK(names() != kind);
    CHECK_EQ(names().substr(0, 10), std::string("adir,zdir,"));
    // Within one type, names stay A→Z either way.
    CHECK(names().find("a.png") < names().find("c.png"));
    for (const char *n : {"name-desc", "kind-desc", "size-asc"}) {
        SortMode m;
        CHECK(parse_sort_mode(n, m));
        CHECK_EQ(std::string(sort_mode_name(m)), std::string(n));
    }
}

TEST(watcher_reports_a_steady_stream) {
    // Writes closer together than the debounce must not hold the reload back
    // for as long as they last: four times the delay at most.
    const std::string d = private_dir("watch-steady");
    EventQueue q;
    Watcher w(q, 50);
    int changes = 0;
    CHECK(w.watch_folder(d, [&] { ++changes; }) > 0);
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1500) && changes == 0; ++i) {
        write_file(d + "/f" + std::to_string(i), "x");
        q.wait(5);
        q.dispatch();
    }
    CHECK(changes > 0); // while the writes were still coming
}

// What FolderModel did before row_index.h: build every path and compare.
static int scan_path(const std::vector<Entry> &v, const std::string &base, const std::string &p) {
    if (p.empty())
        return -1;
    for (std::size_t i = 0; i < v.size(); ++i) {
        const std::string &n = v[i].name;
        if ((!n.empty() && n[0] == '/' ? n : path_join(base, n)) == p)
            return int(i);
    }
    return -1;
}

static int scan_name(const std::vector<Entry> &v, const std::string &name) {
    for (std::size_t i = 0; i < v.size(); ++i)
        if (v[i].name == name || v[i].name.substr(v[i].name.rfind('/') + 1) == name)
            return int(i);
    return -1;
}

TEST(row_index_matches_a_scan) {
    std::vector<Entry> v;
    for (const char *n : {"a", "b.txt", "sub/b.txt", "/abs/a", "sub/deep/c", "b.txt", "\xC3\xB1", "/abs/z", "c", "home"}) {
        Entry e;
        e.name = n;
        v.push_back(std::move(e));
    }
    const char *paths[] = {"", "/", "a", "/a", "/home/a", "/home/b.txt", "/home/sub/b.txt", "/home/sub", "/abs/a",
                           "/abs/z", "/home", "/home/", "/homer/a", "/home//a", "/home//abs/a", "/home/\xC3\xB1",
                           "recent://a", "recent:///abs/a", "/home/zzz", "sub/deep/c"};
    const char *names[] = {"a", "b.txt", "sub/b.txt", "c", "/abs/z", "z", "deep/c", "zzz", "\xC3\xB1", "home"};
    for (const std::string base : {"/home", "/", "recent://", "", "/home/"}) {
        for (std::size_t lookups : {std::size_t(1), std::size_t(1000)}) {
            const RowIndex rows(v, base, lookups);
            for (const char *p : paths) {
                CHECK_EQ(rows.path(p), scan_path(v, base, p));
                CHECK_EQ(find_row_by_path(v, base, p), scan_path(v, base, p));
            }
            for (const char *n : names)
                CHECK_EQ(rows.name(n), scan_name(v, n));
        }
    }
}

TEST(row_index_is_linear) {
    // 60,000 rows looked up 60,000 times is 3.6e9 steps as nested scans
    // (minutes); through the index it is a few milliseconds.
    std::vector<Entry> v(60000);
    for (std::size_t i = 0; i < v.size(); ++i)
        v[i].name = "folder number " + std::to_string(i);
    const auto start = std::chrono::steady_clock::now();
    const RowIndex rows(v, "/some/base", v.size());
    bool all = true;
    for (std::size_t i = 0; i < v.size(); ++i)
        all = all && rows.path("/some/base/" + v[i].name) == int(i) && rows.name("missing " + v[i].name) == -1;
    CHECK(all);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
}

// Several threads and early snapshots must give what reading one entry at a
// time gives: every name once, in the same order, with the same facts.
TEST(threaded_listing_matches_one_by_one) {
    const std::string d = private_dir("threaded");
    static const char *const ends[] = {".txt", ".JPG", "", ".tar.gz", "~", ".cpp", ".é"};
    std::vector<std::string> names;
    for (int i = 0; i < 1500; ++i) {
        std::string n = (i % 11 == 0 ? "." : i % 3 ? "IMG_" : "img_") + std::string(i % 5 == 0 ? "00" : "") +
                        std::to_string(i / 2) + ends[i % 7];
        if (i % 2)
            n = "b" + n;
        write_file(d + "/" + n, std::string(std::size_t(i % 4), 'x'));
        names.push_back(std::move(n));
    }
    for (int i = 0; i < 40; ++i) {
        const std::string n = "folder " + std::to_string(i);
        CHECK(::mkdir((d + "/" + n).c_str(), 0700) == 0);
        CHECK(::symlink(n.c_str(), (d + "/link " + std::to_string(i)).c_str()) == 0);
        CHECK(::symlink("missing", (d + "/broken " + std::to_string(i)).c_str()) == 0);
        names.insert(names.end(), {n, "link " + std::to_string(i), "broken " + std::to_string(i)});
    }
    const int fd = ::open(d.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0);
    const auto same = [](const Entry &a, const Entry &b) {
        return a.name == b.name && a.size == b.size && a.mtime_ns == b.mtime_ns && a.mode == b.mode &&
               a.is_dir == b.is_dir && a.is_link == b.is_link && a.broken_link == b.broken_link &&
               a.hidden == b.hidden && a.link_target == b.link_target && a.kind == b.kind && a.mime == b.mime;
    };
    for (const bool hidden : {false, true})
        for (const SortMode mode : {SortMode::Name, SortMode::Kind}) {
            std::vector<Entry> want;
            for (const std::string &n : names) {
                Entry e;
                if (!hidden && n[0] == '.')
                    continue;
                CHECK(stat_entry(fd, n, e, EntryOptions{}));
                want.push_back(std::move(e));
            }
            // Names are unique but may tie ("IMG_1", "img_1"): the order among
            // ties is the folder's, so compare as sets, then check the order.
            const auto by_name = [](const Entry &a, const Entry &b) { return a.name < b.name; };
            std::sort(want.begin(), want.end(), by_name);
            for (const unsigned threads : {1u, 2u, 4u})
                for (const int interval : {1000000, 0}) {
                    ListOptions opt;
                    opt.show_hidden = hidden;
                    opt.sort = mode;
                    opt.threads = threads;
                    opt.first_progress_ms = opt.progress_interval_ms = interval;
                    const auto ordered = [&](const std::vector<Entry> &v) {
                        for (std::size_t i = 1; i < v.size(); ++i)
                            if (entry_less(v[i], v[i - 1], mode))
                                return false;
                        return true;
                    };
                    std::size_t snaps = 0, last = 0;
                    Listing got = list_folder(d, opt, nullptr, [&](const Listing &s) {
                        ++snaps;
                        CHECK(!s.complete && s.entries.size() >= last && s.entries.size() <= want.size());
                        last = s.entries.size();
                        CHECK(ordered(s.entries));
                    });
                    CHECK((snaps > 0) == (interval == 0));
                    CHECK(got.complete && ordered(got.entries));
                    std::sort(got.entries.begin(), got.entries.end(), by_name);
                    CHECK(got.entries.size() == want.size());
                    CHECK(std::equal(want.begin(), want.end(), got.entries.begin(), got.entries.end(), same));
                }
        }
    ::close(fd);
}

// The shortcut for names without a dot must not hide a rule of the system's.
TEST(dotless_names_get_the_system_type) {
    std::vector<std::string> names = {"noext", "IMG_0001", "README", "readme now", "Makefile", "x~", "x%", "x,v",
                                      "core", "LICENSE", "a b", "ñandú", "x", "Uapi16Manifest.gz", "Uapi16Manifest.zst"};
    if (std::FILE *f = std::fopen("/usr/share/mime/globs2", "re")) {
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            std::string s = line;
            if (s[0] == '#')
                continue;
            s = s.substr(s.find(':', s.find(':') + 1) + 1);
            s = s.substr(0, s.find_first_of(":\n"));
            if (s.find_first_of(".[?") != std::string::npos)
                continue;
            const std::size_t star = s.find('*');
            if (star != std::string::npos)
                s.replace(star, 1, "stem");
            names.push_back(s);
        }
        std::fclose(f);
    }
    for (const std::string &n : names) {
        gboolean unsure = FALSE;
        gchar *type = g_content_type_guess(n.c_str(), nullptr, 0, &unsure);
        const char *mime = platform::mime_from_content_type(type);
        bool uncertain = false;
        CHECK(std::string(mime_for_name(n, &uncertain)) == (mime ? mime : "application/octet-stream"));
        CHECK(uncertain == (unsure != FALSE));
        g_free(type);
    }
}
