// Reading a container image and writing its root disk (INT-CTR-002 to 004,
// IMP-CTR-001 to 003): the readers of JSON, tar, gzip and zstd, the image
// layout, the layers as they are applied, and the EROFS file system that
// comes of them.

#include "container/flatten.hpp"
#include "container/json.hpp"
#include "container/layout.hpp"
#include "container/source.hpp"
#include "container/tar.hpp"
#include "container/tree.hpp"
#include "container_fixture.hpp"
#include "container_run.hpp"

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace mymcli::container;
using mymtest::bytes_of_text;
using mymtest::ErofsReader;
using mymtest::LayoutFiles;
using mymtest::TarWriter;
using mymtest::TempDirectory;

namespace {

/// Whether doing something is refused as a container image's faults are:
/// with a Failure, and nothing else.
bool fails(const std::function<void()>& something) {
    try {
        something();
    } catch (const Failure&) {
        return true;
    }
    return false;
}

Bytes read_all(Source& source) {
    Bytes all;
    std::uint8_t buffer[1000];
    while (const std::size_t got = source.read(buffer, sizeof(buffer))) {
        all.insert(all.end(), buffer, buffer + got);
    }
    return all;
}

std::unique_ptr<Source> memory(const Bytes& bytes) {
    return std::make_unique<MemorySource>(bytes);
}

/// Every entry of an archive, with its data.
std::vector<std::pair<TarEntry, Bytes>> entries_of(const Bytes& archive) {
    MemorySource source(archive);
    TarReader tar(source);
    std::vector<std::pair<TarEntry, Bytes>> all;
    TarEntry entry;
    while (tar.next(entry)) {
        Bytes data;
        std::uint8_t buffer[700];
        while (const std::size_t got = tar.read(buffer, sizeof(buffer))) {
            data.insert(data.end(), buffer, buffer + got);
        }
        all.emplace_back(entry, data);
    }
    return all;
}

/// The root disk of an image of the given layers, each a tar archive.
Bytes root_disk_of(const std::vector<Bytes>& layers,
                   const std::function<Bytes(const Bytes&)>& stored = nullptr,
                   bool archive = false) {
    const TempDirectory directory;
    LayoutFiles files;
    std::vector<Bytes> blobs;
    for (const Bytes& layer : layers) {
        blobs.push_back(stored ? stored(layer) : layer);
    }
    files.image(blobs);
    if (archive) {
        files.write_archive(directory, "layout.tar");
    } else {
        files.write(directory, "layout");
    }
    const Layout layout(directory.path(archive ? "layout.tar" : "layout"));
    flatten(layout, find_image(layout), directory.path("root.img"));
    EXPECT_FALSE(directory.has("root.img.partial"));
    return directory.read("root.img");
}

} // namespace

// IMP-CTR-001: the JSON a manifest and a configuration are written in.
TEST(Container, ReadsJson) {
    const Json json =
        Json::parse(R"( {"a": [1, -2.5e2, true, false, null], "s": "x\"\\\/\n\u00e9\ud83d\ude00",
                                       "o": {"k": "first", "k": "last"}, "e": {}, "l": [] } )");
    ASSERT_TRUE(json.is(Json::Kind::object));
    const Json* const a = json.find("a");
    ASSERT_NE(a, nullptr);
    ASSERT_EQ(a->items.size(), 5u);
    EXPECT_EQ(a->items[0].number, 1);
    EXPECT_EQ(a->items[1].number, -250);
    EXPECT_TRUE(a->items[2].boolean);
    EXPECT_TRUE(a->items[4].is(Json::Kind::null));
    EXPECT_EQ(json.text("s"), "x\"\\/\n\xc3\xa9\xf0\x9f\x98\x80");
    EXPECT_EQ(json.find("o")->text("k"), "last");
    EXPECT_EQ(json.text("missing"), "");
    EXPECT_EQ(json.text("a"), "") << "not a string";
    EXPECT_EQ(json.find("missing"), nullptr);
    EXPECT_TRUE(json.strings("missing").empty());
    EXPECT_EQ(Json::parse(R"({"l":["a","b"]})").strings("l"), (std::vector<std::string>{"a", "b"}));
    EXPECT_TRUE(fails([&] { Json::parse(R"({"l":["a",1]})").strings("l"); }));
    EXPECT_TRUE(fails([&] { Json::parse(R"({"l":"a"})").strings("l"); }));
}

// IMP-CTR-002: what is not JSON is refused, however it is not.
TEST(Container, RefusesWhatIsNotJson) {
    for (const char* const text : {"",
                                   " ",
                                   "{",
                                   "}",
                                   "[1,]",
                                   "{\"a\":}",
                                   "{\"a\" 1}",
                                   "{a:1}",
                                   "\"open",
                                   "\"bad\\q\"",
                                   "\"\\u12g4\"",
                                   "\"\\ud800x\"",
                                   "\"\\udc00\"",
                                   "01",
                                   "1.",
                                   "-",
                                   "1e",
                                   "tru",
                                   "nul",
                                   "[1] 2",
                                   "{\"a\":1,}",
                                   "\"tab\there\"",
                                   "[1 2]"}) {
        EXPECT_TRUE(fails([&] { Json::parse(text); })) << text;
    }
    // Nested deeper than anything honest is.
    EXPECT_TRUE(fails([&] { Json::parse(std::string(100, '[') + std::string(100, ']')); }));
    EXPECT_NO_THROW(Json::parse(std::string(40, '[') + std::string(40, ']')));
}

// IMP-CTR-001: the entries of a tar archive, of every kind a layer has, with
// the names, sizes and attributes that the plain header has no room for.
TEST(Container, ReadsTarArchives) {
    TarWriter tar;
    const std::string long_name = std::string(120, 'd') + "/" + std::string(90, 'f');
    tar.directory("etc/", 0750, {5, 6, 1234, {}});
    tar.file("etc/motd", bytes_of_text("hello\n"), 0640);
    tar.file(long_name, Bytes(1500, 0x61));
    tar.symlink("lib", "usr/lib");
    tar.hard_link("etc/motd2", "etc/motd");
    tar.special('6', "run/pipe");
    tar.special('3', "dev/null");
    tar.file(
        "caps", {}, 0755,
        {0, 0, 7, {{"security.capability", std::string("\1\0\0\2", 4)}, {"user.note", "a note"}}});
    // GNU's way with a long name, and with a number octal has no room for.
    tar.raw(TarWriter::header('L', "././@LongLink", "", 0, long_name.size() + 1));
    Bytes name(long_name.begin(), long_name.end());
    name.push_back(0);
    tar.data(name);
    Bytes header = TarWriter::header('0', "short", "", 0600, 0);
    header[124] = 0x80; // the size, in binary
    std::fill(header.begin() + 125, header.begin() + 135, std::uint8_t{0});
    header[135] = 3;
    TarWriter::finish(header);
    tar.raw(header);
    tar.data(bytes_of_text("abc"));
    // A ustar name in two parts.
    header = TarWriter::header('0', "leaf", "", 0644, 0);
    std::memcpy(header.data() + 345, "some/prefix", 11);
    TarWriter::finish(header);
    tar.raw(header);

    const auto entries = entries_of(tar.finish());
    ASSERT_EQ(entries.size(), 10u);
    EXPECT_EQ(entries[0].first.kind, TarEntry::Kind::directory);
    EXPECT_EQ(entries[0].first.name, "etc/");
    EXPECT_EQ(entries[0].first.mode, 0750u);
    EXPECT_EQ(entries[0].first.uid, 5u);
    EXPECT_EQ(entries[0].first.gid, 6u);
    EXPECT_EQ(entries[0].first.mtime, 1234);
    EXPECT_EQ(entries[1].first.kind, TarEntry::Kind::file);
    EXPECT_EQ(entries[1].second, bytes_of_text("hello\n"));
    EXPECT_EQ(entries[2].first.name, long_name);
    EXPECT_EQ(entries[2].second, Bytes(1500, 0x61));
    EXPECT_EQ(entries[3].first.kind, TarEntry::Kind::symbolic_link);
    EXPECT_EQ(entries[3].first.link, "usr/lib");
    EXPECT_EQ(entries[4].first.kind, TarEntry::Kind::hard_link);
    EXPECT_EQ(entries[4].first.link, "etc/motd");
    EXPECT_EQ(entries[5].first.kind, TarEntry::Kind::fifo);
    EXPECT_EQ(entries[6].first.kind, TarEntry::Kind::character_device);
    ASSERT_EQ(entries[7].first.xattrs.size(), 2u);
    EXPECT_EQ(entries[7].first.xattrs[0].first, "security.capability");
    EXPECT_EQ(entries[7].first.xattrs[0].second, (Bytes{1, 0, 0, 2}));
    EXPECT_EQ(entries[7].first.xattrs[1].second, bytes_of_text("a note"));
    EXPECT_EQ(entries[8].first.name, long_name);
    EXPECT_TRUE(entries[8].first.xattrs.empty()) << "attributes are of the entry they precede";
    EXPECT_EQ(entries[8].second, bytes_of_text("abc"));
    EXPECT_EQ(entries[9].first.name, "some/prefix/leaf");
    EXPECT_EQ(entries_of({}).size(), 0u) << "nothing at all is an archive of nothing";
}

// IMP-CTR-002: an archive that is malformed, or uses what the reader has
// not, is refused.
TEST(Container, RefusesAMalformedTarArchive) {
    TarWriter good;
    good.file("a", bytes_of_text("data"));
    const Bytes archive = good.finish();

    Bytes bad = archive;
    bad[0] = 'b'; // the checksum no longer holds
    EXPECT_TRUE(fails([&] { entries_of(bad); }));
    EXPECT_TRUE(fails([&] { entries_of(Bytes(archive.begin(), archive.begin() + 300)); }));
    EXPECT_TRUE(fails([&] { entries_of(Bytes(archive.begin(), archive.begin() + 514)); }))
        << "the data is cut short";
    for (const char type : {'S', 'V', 'M', 'Z'}) {
        TarWriter tar;
        tar.raw(TarWriter::header(type, "sparse", "", 0644, 0));
        EXPECT_TRUE(fails([&] { entries_of(tar.finish()); })) << type;
    }
    {
        TarWriter tar; // a pax header longer than any is
        tar.raw(TarWriter::header('x', "pax", "", 0644, std::uint64_t{1} << 30));
        EXPECT_TRUE(fails([&] { entries_of(tar.finish()); }));
    }
    for (const char* const records :
         {"9 path=a", "5 a=b\n", "0 path=a\n", "x path=a\n", "99 path=a\n", "8 nopath\n"}) {
        TarWriter tar;
        tar.raw(TarWriter::header('x', "pax", "", 0644, std::strlen(records)));
        tar.data(bytes_of_text(records));
        tar.file("a", {});
        EXPECT_TRUE(fails([&] { entries_of(tar.finish()); })) << records;
    }
    {
        Bytes header = TarWriter::header('0', "a", "", 0644, 0);
        header[124] = 'x'; // a size that is no number
        TarWriter::finish(header);
        TarWriter tar;
        tar.raw(header);
        EXPECT_TRUE(fails([&] { entries_of(tar.finish()); }));
    }
}

// INT-CTR-002, IMP-CTR-001: a layer may be plain, gzip or zstd, and is told
// by how it begins.
TEST(Container, ReadsGzipAndZstd) {
    Bytes data(300'000);
    for (std::size_t index = 0; index < data.size(); ++index) {
        data[index] = static_cast<std::uint8_t>(index * 31 + index / 7);
    }
    EXPECT_EQ(read_all(*decompressed(memory(data))), data) << "plain";
    EXPECT_EQ(read_all(*decompressed(memory(mymtest::gzip_stored(data)))), data);
    EXPECT_EQ(read_all(*decompressed(memory(mymtest::zstd_raw(data)))), data);
    EXPECT_EQ(read_all(*decompressed(memory({}))), Bytes());
    EXPECT_EQ(read_all(*decompressed(memory({0x1f}))), (Bytes{0x1f})) << "too short to be either";

    // Several members, as gzip allows, and several frames.
    Bytes twice = mymtest::gzip_stored(data);
    const Bytes more = mymtest::gzip_stored(bytes_of_text("more"));
    twice.insert(twice.end(), more.begin(), more.end());
    twice.resize(twice.size() + 700); // and padding after them
    Bytes both = data;
    both.insert(both.end(), {'m', 'o', 'r', 'e'});
    EXPECT_EQ(read_all(*decompressed(memory(twice))), both);
    twice = mymtest::zstd_raw(data);
    const Bytes frame = mymtest::zstd_raw(bytes_of_text("more"));
    twice.insert(twice.end(), frame.begin(), frame.end());
    EXPECT_EQ(read_all(*decompressed(memory(twice))), both);

    // IMP-CTR-002: one that is cut short, or damaged, is refused.
    Bytes gzip = mymtest::gzip_stored(data);
    EXPECT_TRUE(
        fails([&] { read_all(*decompressed(memory(Bytes(gzip.begin(), gzip.end() - 3)))); }));
    EXPECT_TRUE(
        fails([&] { read_all(*decompressed(memory(Bytes(gzip.begin(), gzip.begin() + 5000)))); }));
    gzip[gzip.size() - 6] ^= 1; // the checksum
    EXPECT_TRUE(fails([&] { read_all(*decompressed(memory(gzip))); }));
    gzip = mymtest::gzip_stored(data);
    gzip[12] ^= 0xff; // the length of the first block
    EXPECT_TRUE(fails([&] { read_all(*decompressed(memory(gzip))); }));
    Bytes zstd = mymtest::zstd_raw(data);
    EXPECT_TRUE(
        fails([&] { read_all(*decompressed(memory(Bytes(zstd.begin(), zstd.end() - 10)))); }));
    zstd[4] = 0xff; // a header there is none of
    EXPECT_TRUE(fails([&] { read_all(*decompressed(memory(zstd))); }));
}

// INT-CTR-002: the image for linux/riscv64 is found through the index, among
// images for other machines, in a directory or in a tar archive of one.
TEST(Container, FindsTheImageForThisMachine) {
    TarWriter tar;
    tar.file("hello", bytes_of_text("hi"));
    const Bytes layer = tar.finish();
    const TempDirectory directory;

    LayoutFiles files;
    files.image({bytes_of_text("not a layer at all")}, "amd64");
    const std::string ours = files.image({layer, mymtest::gzip_stored(layer)}, "riscv64",
                                         R"("Entrypoint":["/hello"],"Env":["A=b"])");
    files.image({layer}, "arm64");
    files.write(directory, "layout");
    files.write_archive(directory, "layout.tar");
    for (const char* const name : {"layout", "layout.tar"}) {
        const Layout layout(directory.path(name));
        const Image image = find_image(layout);
        EXPECT_EQ("sha256:" + image.manifest_digest, ours) << name;
        ASSERT_EQ(image.layers.size(), 2u);
        EXPECT_EQ(image.layers[0], mymtest::sha256_hex(layer));
        EXPECT_EQ(image.config.text("architecture"), "riscv64");
        EXPECT_EQ(image.config.find("config")->strings("Entrypoint"),
                  (std::vector<std::string>{"/hello"}));
    }

    // An index that leads to another, and a descriptor that does not say
    // what machine its image is for: the configuration says.
    LayoutFiles nested;
    nested.image({layer}, "amd64", "", false);
    const std::string inner = nested.image({layer}, "riscv64", "", false);
    const std::string index = nested.blob(bytes_of_text(nested.index()));
    nested.manifests = {"{\"digest\":\"" + index + "\"}"};
    nested.write(directory, "nested");
    EXPECT_EQ("sha256:" + find_image(Layout(directory.path("nested"))).manifest_digest, inner);

    // No image for this machine.
    LayoutFiles others;
    others.image({layer}, "amd64");
    others.image({layer}, "arm64", "", false);
    others.write(directory, "others");
    EXPECT_TRUE(fails([&] { find_image(Layout(directory.path("others"))); }));
    LayoutFiles none;
    none.write(directory, "none");
    EXPECT_TRUE(fails([&] { find_image(Layout(directory.path("none"))); }));
    EXPECT_TRUE(fails([&] { Layout(directory.path("not-there.tar")); }));
    EXPECT_TRUE(fails([&] { find_image(Layout(directory.path())); }))
        << "a directory that is no layout";
}

// IMP-CTR-002, INT-CTR-004: a layout whose parts are not what their digests
// say, or that names them by what is no digest, is refused.
TEST(Container, RefusesALayoutThatIsNotWhatItSays) {
    TarWriter tar;
    tar.file("hello", bytes_of_text("hi"));
    const Bytes layer = tar.finish();
    const TempDirectory directory;
    const auto fails = [&](const std::function<void(LayoutFiles&)>& spoil, const char* what) {
        LayoutFiles files;
        files.image({layer});
        files.files["index.json"] = bytes_of_text(files.index());
        spoil(files);
        const std::string name = "layout-" + std::to_string(directory.has("x") ? 0 : std::rand());
        for (const auto& [file, data] : files.files) {
            directory.write(name + "/" + file, data);
        }
        try {
            const Layout layout(directory.path(name));
            flatten(layout, find_image(layout), directory.path(name + ".img"));
            ADD_FAILURE() << "was not refused: " << what;
        } catch (const Failure&) { // NOLINT(bugprone-empty-catch): what was expected
        }
        EXPECT_FALSE(directory.has(name + ".img")) << what;
        EXPECT_FALSE(directory.has(name + ".img.partial")) << "INT-CTR-004: " << what;
    };
    const auto blob_named = [](LayoutFiles& files, const Bytes& content) -> Bytes& {
        return files.files.at("blobs/sha256/" + mymtest::sha256_hex(content));
    };
    fails([&](LayoutFiles& files) { blob_named(files, layer)[600] ^= 1; }, "a layer was changed");
    fails([&](LayoutFiles& files) { blob_named(files, layer).resize(1024); },
          "a layer was cut short");
    fails([&](LayoutFiles& files) { blob_named(files, layer).push_back(0); },
          "a layer has more after its end");
    fails(
        [](LayoutFiles& files) {
            for (auto& [name, data] : files.files) {
                if (!data.empty() && data[0] == '{' && name != "index.json" &&
                    std::string(data.begin(), data.end()).find("layers") != std::string::npos) {
                    data.push_back(' ');
                }
            }
        },
        "the manifest was changed");
    fails([](LayoutFiles& files) { files.files["index.json"] = bytes_of_text("{}"); },
          "the index lists nothing");
    fails([](LayoutFiles& files) { files.files["index.json"] = bytes_of_text("[1"); },
          "the index is not JSON");
    for (const char* const digest :
         {"sha512:00", "sha256:../../../../etc/passwd",
          "sha256:E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855",
          "sha256:e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b85", ""}) {
        fails(
            [&](LayoutFiles& files) {
                files.files["index.json"] =
                    bytes_of_text(std::string("{\"manifests\":[{\"digest\":\"") + digest + "\"}]}");
            },
            digest);
    }
}

// INT-CTR-003: the layers are applied in order. A whiteout takes away what
// the layers below had, an opaque directory all that they had in it, and
// neither what its own layer adds, wherever in the layer it stands.
TEST(Container, AppliesLayersInOrder) {
    TarWriter first;
    first.directory("keep", 0700);
    first.file("keep/a", bytes_of_text("a1"));
    first.file("keep/gone", bytes_of_text("gone"));
    first.directory("emptied");
    first.file("emptied/old", bytes_of_text("old"));
    first.directory("emptied/sub");
    first.file("emptied/sub/deep", bytes_of_text("deep"));
    first.file("replaced", bytes_of_text("a file"));
    first.directory("turned");
    first.file("turned/inside", bytes_of_text("inside"));
    first.symlink("link", "keep");
    first.special('3', "device");
    first.file("implied/by/its/path", bytes_of_text("p"));

    TarWriter second;
    second.file("emptied/new", bytes_of_text("new")); // before the marker that empties
    second.opaque("emptied");
    second.directory("emptied/sub"); // of this layer: it stays, and is empty
    second.whiteout("keep", "gone");
    second.file("keep/a", bytes_of_text("a2"));
    second.file("keep/b", bytes_of_text("b"));
    second.directory("replaced"); // a directory where a file was
    second.file("replaced/now", bytes_of_text("now"));
    second.file("turned", bytes_of_text("a file now")); // and a file where one was
    second.whiteout("", "link");
    second.whiteout("nowhere", "at-all");
    second.directory("keep", 0755); // a directory over a directory keeps what is in it

    TarWriter third;
    third.file("./keep/gone", bytes_of_text("back")); // a name may begin with ./
    third.file("/absolute", bytes_of_text("abs"));    // or with /, and is in the root still
    third.special('3', "keep/b");                     // a device in a file's place: neither

    const ErofsReader disk(root_disk_of({first.finish(), second.finish(), third.finish()}));
    ASSERT_TRUE(disk.ok());
    std::vector<std::string> names;
    for (const auto& [path, file] : disk.files()) {
        names.push_back(path);
    }
    EXPECT_EQ(names, (std::vector<std::string>{
                         "", "absolute", "emptied", "emptied/new", "emptied/sub", "implied",
                         "implied/by", "implied/by/its", "implied/by/its/path", "keep", "keep/a",
                         "keep/gone", "replaced", "replaced/now", "turned"}));
    EXPECT_EQ(disk.text("keep/a"), "a2");
    EXPECT_EQ(disk.text("keep/gone"), "back");
    EXPECT_EQ(disk.text("turned"), "a file now");
    EXPECT_EQ(disk.text("replaced/now"), "now");
    EXPECT_EQ(disk.text("absolute"), "abs");
    EXPECT_EQ(disk.at("keep").mode, 0040755);
    EXPECT_EQ(disk.at("implied").mode, 0040755) << "a directory no layer described";
}

// INT-CTR-003, IMP-CTR-001: a root disk keeps what a file is: its bytes, its
// owner, mode and time, its other names, where a link points, and its
// extended attributes.
TEST(Container, ARootDiskHoldsWhatTheImageHolds) {
    Bytes large(3 * 4096 + 17);
    for (std::size_t index = 0; index < large.size(); ++index) {
        large[index] = static_cast<std::uint8_t>(index % 251);
    }
    TarWriter tar;
    tar.directory("", 0751, {0, 0, 99, {}}); // the root itself
    tar.file("bin/tool", large, 04755, {0, 0, 1'600'000'000, {}});
    tar.hard_link("bin/also", "bin/tool");
    tar.hard_link("third-name", "bin/also");
    tar.file("home/user/note", bytes_of_text("mine"), 0600,
             {1000,
              100'000,
              1'650'000'000,
              {{"user.comment", "text"},
               {"security.capability", std::string("\1\0\0\2\0\0\0\0", 8)},
               {"trusted.overlay.x", ""},
               {"system.posix_acl_access", "acl"},
               {"unknown.namespace", "dropped"}}});
    tar.file("empty", {});
    tar.file("exactly-a-block", Bytes(4096, 7));
    tar.symlink("lib", "usr/lib/riscv64-linux-gnu");
    tar.symlink("long-link", std::string(300, 'l'));
    tar.special('6', "run/fifo");
    tar.directory("sticky", 01777);
    std::vector<std::string> many;
    for (int index = 0; index < 500; ++index) {
        many.push_back("many/" + std::string(1 + static_cast<std::size_t>(index % 200), 'n') +
                       std::to_string(index));
        tar.file(many.back(), bytes_of_text(std::to_string(index)));
    }
    tar.file("many/.hidden", {});
    tar.file("many/-dash", {}); // sorts before `.`

    const Bytes image = root_disk_of({tar.finish()});
    const ErofsReader disk(image);
    ASSERT_TRUE(disk.ok());
    EXPECT_EQ(disk.at("").mode, 0040751);
    EXPECT_EQ(disk.at("").mtime, 99u);
    EXPECT_EQ(disk.at("").links, 2u + 5) << "two, and one for each directory in it";
    EXPECT_EQ(disk.at("bin/tool").data, large);
    EXPECT_EQ(disk.at("bin/tool").mode, 0104755);
    EXPECT_EQ(disk.at("bin/tool").mtime, 1'600'000'000u);
    EXPECT_EQ(disk.at("bin/tool").links, 3u);
    EXPECT_EQ(disk.at("bin/also").nid, disk.at("bin/tool").nid) << "one file, of three names";
    EXPECT_EQ(disk.at("third-name").nid, disk.at("bin/tool").nid);
    const ErofsReader::File& note = disk.at("home/user/note");
    EXPECT_EQ(note.uid, 1000u);
    EXPECT_EQ(note.gid, 100'000u);
    EXPECT_EQ(note.mode, 0100600);
    EXPECT_EQ(note.links, 1u);
    EXPECT_EQ(note.xattrs.size(), 4u) << "an attribute EROFS has no place for is left out";
    EXPECT_EQ(note.xattrs.at("user.comment"), bytes_of_text("text"));
    EXPECT_EQ(note.xattrs.at("security.capability"), (Bytes{1, 0, 0, 2, 0, 0, 0, 0}));
    EXPECT_EQ(note.xattrs.at("trusted.overlay.x"), Bytes());
    EXPECT_EQ(note.xattrs.at("system.posix_acl_access"), bytes_of_text("acl"));
    EXPECT_TRUE(disk.at("empty").data.empty());
    EXPECT_EQ(disk.at("exactly-a-block").data, Bytes(4096, 7));
    EXPECT_EQ(disk.at("lib").mode, 0120777);
    EXPECT_EQ(disk.text("lib"), "usr/lib/riscv64-linux-gnu");
    EXPECT_EQ(disk.text("long-link"), std::string(300, 'l'));
    EXPECT_EQ(disk.at("run/fifo").mode, 0010644);
    EXPECT_EQ(disk.at("sticky").mode, 0041777);
    EXPECT_EQ(disk.at("home").links, 3u);
    // A directory of many blocks: every name is there, and in order.
    for (std::size_t index = 0; index < many.size(); ++index) {
        ASSERT_TRUE(disk.has(many[index])) << many[index];
        EXPECT_EQ(disk.text(many[index]), std::to_string(index));
    }
    EXPECT_TRUE(disk.has("many/.hidden"));
    EXPECT_TRUE(disk.has("many/-dash"));
    EXPECT_GT(disk.at("many").data.size(), 5u * 4096);
    EXPECT_EQ(disk.inodes(), disk.files().size() - 2) << "a file of three names is one";
    EXPECT_EQ(image.size() % 4096, 0u) << "whole blocks, and so whole sectors (BEH-DEV-060)";
}

// INT-CTR-003, IMP-CTR-003: the same image gives the same root disk, byte
// for byte, from a directory or an archive, at any time, and nothing of the
// host is in it.
TEST(Container, TheSameImageGivesTheSameRootDisk) {
    TarWriter tar;
    tar.file("a", bytes_of_text("a"));
    tar.file("dir/b", Bytes(10'000, 2));
    tar.symlink("l", "a");
    const Bytes layer = tar.finish();
    const Bytes from_directory = root_disk_of({layer});
    EXPECT_EQ(root_disk_of({layer}), from_directory);
    EXPECT_EQ(root_disk_of({layer}, nullptr, true), from_directory) << "from an archive";
    // However a layer is stored, its files are the same; the image is
    // another, and says so in its identifier and nowhere else.
    Bytes gzipped = root_disk_of({layer}, mymtest::gzip_stored);
    Bytes zstd = root_disk_of({layer}, mymtest::zstd_raw);
    ASSERT_EQ(gzipped.size(), from_directory.size());
    EXPECT_NE(gzipped, from_directory);
    Bytes plain = from_directory;
    for (Bytes* const disk : {&gzipped, &zstd, &plain}) {
        std::fill(disk->begin() + 1024 + 48, disk->begin() + 1024 + 64, std::uint8_t{0});
    }
    EXPECT_EQ(gzipped, plain);
    EXPECT_EQ(zstd, plain);
    // An image of nothing is a file system all the same.
    const ErofsReader empty(root_disk_of({}));
    ASSERT_TRUE(empty.ok());
    EXPECT_EQ(empty.files().size(), 1u);
}

// IMP-CTR-002, INT-CTR-004: a name that would leave the image's root is
// refused, and so is a link to what is not there. Nothing is written.
TEST(Container, RefusesNamesThatLeaveTheRoot) {
    const auto refused = [](const std::function<void(TarWriter&)>& add) {
        TarWriter tar;
        tar.file("ok", bytes_of_text("ok"));
        add(tar);
        const TempDirectory directory;
        LayoutFiles files;
        files.image({tar.finish()});
        files.write(directory, "layout");
        const Layout layout(directory.path("layout"));
        try {
            flatten(layout, find_image(layout), directory.path("root.img"));
        } catch (const Failure&) {
            return !directory.has("root.img") && !directory.has("root.img.partial");
        }
        return false;
    };
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.file("../outside", {}); }));
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.file("a/b/../../../outside", {}); }));
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.file("..", {}); }));
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.directory("a/.."); }));
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.hard_link("in", "../outside"); }));
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.hard_link("in", "not-there"); }));
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.hard_link("in", "in"); }));
    EXPECT_TRUE(refused([](TarWriter& tar) {
        tar.directory("dir");
        tar.hard_link("in", "dir");
    }));
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.file(std::string(300, 'n'), {}); }))
        << "a name longer than a name can be";
    EXPECT_TRUE(refused([](TarWriter& tar) { tar.whiteout("..", "x"); }));
    // Where a symbolic link points is the guest's affair, and not followed.
    EXPECT_FALSE(refused([](TarWriter& tar) { tar.symlink("out", "../../../etc/passwd"); }));
    EXPECT_FALSE(refused([](TarWriter& tar) { tar.file("a/./b//c", {}); }));
}

// INT-CTR-004, IMP-CTR-005: an image that would come to more than a root disk may be is
// refused before its files are written.
TEST(Container, RefusesAnImageLargerThanARootDiskMayBe) {
    TarWriter tar;
    tar.file("big", Bytes(200'000, 1));
    const TempDirectory directory;
    LayoutFiles files;
    files.image({tar.finish()});
    files.write(directory, "layout");
    const Layout layout(directory.path("layout"));
    const Image image = find_image(layout);
    EXPECT_TRUE(fails([&] { flatten(layout, image, directory.path("root.img"), 100'000); }));
    EXPECT_FALSE(directory.has("root.img"));
    EXPECT_FALSE(directory.has("root.img.partial"));
    EXPECT_NO_THROW(flatten(layout, image, directory.path("root.img"), 300'000));
    EXPECT_TRUE(ErofsReader(directory.read("root.img")).ok());
}

// INT-CTR-007, INT-CTR-008: what the init is told to run is the image's
// command, environment, working directory and user, with what the command
// line gives in place of them, as records of a name and a value.
TEST(Container, SettlesWhatAContainerRuns) {
    const Json config = Json::parse(R"({"Entrypoint":["/bin/app","--serve"],"Cmd":["a","b c"],
        "Env":["PATH=/bin","MODE=image","KEEP=1"],"WorkingDir":"/srv","User":"app:staff",
        "ExposedPorts":{"80/tcp":{}},"Volumes":{"/data":{}},"StopSignal":"SIGTERM"})");
    const auto records = [](const std::vector<char>& settings) {
        std::vector<std::pair<std::string, std::string>> all;
        std::size_t at = 0;
        while (at < settings.size()) {
            const std::string name(settings.data() + at);
            at += name.size() + 1;
            const std::string value(settings.data() + at);
            at += value.size() + 1;
            all.emplace_back(name, value);
        }
        return all;
    };
    using Records = std::vector<std::pair<std::string, std::string>>;
    mymcli::ContainerOptions options;
    EXPECT_EQ(records(mymcli::container_settings(options, config)), (Records{{"arg", "/bin/app"},
                                                                             {"arg", "--serve"},
                                                                             {"arg", "a"},
                                                                             {"arg", "b c"},
                                                                             {"env", "PATH=/bin"},
                                                                             {"env", "MODE=image"},
                                                                             {"env", "KEEP=1"},
                                                                             {"cwd", "/srv"},
                                                                             {"user", "app:staff"},
                                                                             {"hostname", "mym"}}));

    options.arguments = {"other", ""};
    options.environment = {"MODE=given", "NEW=a=b", "MODE=again"};
    options.working_directory = "/tmp";
    options.user = "0";
    options.volumes = {"disk.img:/data", "C:\\disks\\two.img:/more:ro"};
    EXPECT_EQ(records(mymcli::container_settings(options, config)),
              (Records{{"arg", "/bin/app"},
                       {"arg", "--serve"},
                       {"arg", "other"},
                       {"arg", ""},
                       {"env", "PATH=/bin"},
                       {"env", "KEEP=1"},
                       {"env", "NEW=a=b"},
                       {"env", "MODE=again"},
                       {"cwd", "/tmp"},
                       {"user", "0"},
                       {"hostname", "mym"},
                       {"volume", "rw:/data"},
                       {"volume", "ro:/more"}}));

    // An entrypoint given takes the image's Cmd away with its Entrypoint.
    mymcli::ContainerOptions entry;
    entry.entrypoint = "/bin/sh";
    EXPECT_EQ(records(mymcli::container_settings(entry, config))[1].first, "env");
    entry.arguments = {"-c", "true"};
    EXPECT_EQ(records(mymcli::container_settings(entry, config))[2],
              (std::pair<std::string, std::string>{"arg", "true"}));

    // An image that says nothing runs what it is given, from the root, as root.
    const Json nothing = Json::parse("{}");
    mymcli::ContainerOptions given;
    given.arguments = {"/hello"};
    EXPECT_EQ(records(mymcli::container_settings(given, nothing)),
              (Records{{"arg", "/hello"}, {"hostname", "mym"}}));
    EXPECT_EQ(records(mymcli::container_settings(given, Json::parse(R"({"Cmd":null,"Env":null})"))),
              (Records{{"arg", "/hello"}, {"hostname", "mym"}}));

    const auto refused = [&](const std::function<void(mymcli::ContainerOptions&)>& change,
                             const Json& image) {
        mymcli::ContainerOptions changed;
        changed.arguments = {"/hello"};
        change(changed);
        return fails([&] { mymcli::container_settings(changed, image); });
    };
    EXPECT_TRUE(fails([&] { mymcli::container_settings({}, nothing); })) << "no command";
    EXPECT_TRUE(refused([](auto& o) { o.environment = {"NOVALUE"}; }, nothing));
    EXPECT_TRUE(refused([](auto& o) { o.environment = {"=x"}; }, nothing));
    EXPECT_TRUE(refused([](auto& o) { o.working_directory = "relative"; }, nothing));
    EXPECT_TRUE(refused([](auto& o) { o.volumes = {"only-a-file"}; }, nothing));
    EXPECT_TRUE(refused([](auto& o) { o.volumes = {"file:relative"}; }, nothing));
    EXPECT_TRUE(refused([](auto& o) { o.volumes = {":/path"}; }, nothing));
    EXPECT_TRUE(refused([](auto& o) { o.volumes = {"a:/1", "b:/2", "c:/3", "d:/4"}; }, nothing));
    EXPECT_TRUE(refused([](auto& o) { o.arguments = {std::string("a\0b", 3)}; }, nothing));
    EXPECT_TRUE(refused([](auto&) {}, Json::parse(R"({"Env":"not a list"})")));
    EXPECT_TRUE(refused([](auto&) {}, Json::parse(R"({"Entrypoint":[1]})")));
}
