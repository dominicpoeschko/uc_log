// The front-end-neutral questions (Questions.hpp): what each one says, and the choices under its field - the answers
// before, a few numbers, the addresses a socket binds, the J-Links on USB, a directory's entries (a tree of its own
// under the temporary directory), the data symbols that match, the log's times. No window, no clock.
#include "support/Check.hpp"
#include "support/CheckFmt.hpp"
#include "uc_log/printer/Questions.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace uc_log::printer;

namespace {

std::vector<std::string> texts(std::vector<Choice> const& choices) {
    std::vector<std::string> out;
    out.reserve(choices.size());
    for(auto const& c : choices) { out.push_back(c.text); }
    return out;
}

void everyQuestionSaysWhat() {
    for(auto f = static_cast<unsigned>(Field::search);
        f <= static_cast<unsigned>(Field::profileCores);
        ++f)
    {
        auto const q = questionOf(static_cast<Field>(f), 3);
        CHECK(!q.title.empty() && !q.about.empty() && !q.placeholder.empty(),
              fmt::format("question {}: a title, what it is about, a placeholder", f).c_str());
    }
    CHECK(questionOf(Field::duplexPort, 3).title.contains("channel 3"), "a channel's port: which");
    CHECK(
      questionOf(Field::host, 0, Backend::probe).title.contains("The Kvasir probe at an address")
        && questionOf(Field::host, 0, Backend::jlink).title.contains("The J-Link at an address"),
      "the address: whose");
    CHECK(questionOf(Field::watch, 0).firstMarked && !questionOf(Field::probe, 0).firstMarked,
          "the watch's first match is marked (part of a name is no answer); a probe is typed");
}

void recentAndNumbers() {
    std::vector<std::string> const recent{"usb error", "i2c timeout", "usb reset"};
    CHECK_EQ(texts(recentChoices(recent, "USB")),
             (std::vector<std::string>{"usb error", "usb reset"}),
             "the answers before that hold every word, case aside, newest first");
    CHECK_EQ(recentChoices(recent, "").size(), std::size_t{3}, "an empty field: all of them");
    auto const n = numberChoices({1, 5, 10}, 5, "s");
    CHECK(n.size() == 3 && n[1].on && n[1].value == "5" && n[1].text == "5 s" && !n[0].on,
          "a few numbers, the one now ticked");
}

void addresses() {
    auto const c = addressChoices(
      {
        {"192.0.2.5", "eth0"}
    },
      "0.0.0.0");
    CHECK(c.size() == 5 && c[0].value == "127.0.0.1" && c[1].value == "0.0.0.0" && c[1].on
            && !c[0].on,
          "loopback first, every interface next, the one now ticked");
    CHECK(c[4].value == "192.0.2.5" && c[4].detail.contains("eth0"),
          "then this machine's own, with its interface");
    CHECK(isIpAddress("127.0.0.1") && isIpAddress("::1") && isIpAddress("fd00::7"),
          "IPv4 and IPv6 addresses");
    CHECK(!isIpAddress("localhost") && !isIpAddress("1.2.3") && !isIpAddress(""),
          "no host names, nothing half");
    for(auto const& own : localAddresses()) {
        CHECK(isIpAddress(own.address) && own.address != "127.0.0.1" && own.address != "::1",
              fmt::format("this machine's {}: an address, not loopback", own.address).c_str());
    }
}

ProbePick pick(Backend     backend,
               ConnectBy   by,
               std::string name = {}) {
    return {.backend = backend, .by = by, .name = std::move(name)};
}

TargetPort::Probe usbJLink() {
    return {.serialNumber = 123,
            .product      = "J-Link",
            .nickName     = "left",
            .onUsb        = true,
            .kvasir       = false};
}

TargetPort::Probe ipJLink() {
    return {.serialNumber = 456,
            .product      = "J-Link",
            .nickName     = {},
            .onUsb        = false,
            .kvasir       = false};
}

TargetPort::Probe foundKvasir() {
    return {.serialNumber = 0x5100'0001,
            .product      = "Kvasir probe at 192.0.2.9",
            .nickName     = "bench",
            .onUsb        = false,
            .kvasir       = true};
}

TargetPort::Probe usbKvasir() {
    return {.serialNumber = 0x0BAD'F00D,
            .product      = "Kvasir probe",
            .nickName     = "1-4",
            .onUsb        = true,
            .kvasir       = true};
}

// both kinds, whichever is chosen now
void probes() {
    std::vector<TargetPort::Probe> const all{usbJLink(), ipJLink(), foundKvasir(), usbKvasir()};
    ProbePick const                      left{Backend::jlink, ConnectBy::usb, "left"};
    auto const                           c = probeChoices(all, left);
    CHECK_EQ(texts(c),
             (std::vector<std::string>{"any",
                                       "J-Link 123 \"left\"",
                                       "J-Link 456",
                                       "Kvasir probe at 192.0.2.9 51000001 \"bench\"",
                                       "Kvasir probe 0BADF00D \"1-4\""}),
             "the only one of the way chosen, then every probe of both kinds");
    CHECK(c[1].on && std::ranges::count_if(c, &Choice::on) == 1, "one ticked, by its nickname");
    CHECK(c[0].detail == "the only J-Link on USB" && c[1].detail == "on USB"
            && c[3].detail == "on the network",
          "where each is");
    ProbePick const searched{Backend::probe, ConnectBy::search, "51000001"};
    auto const      k = probeChoices(all, searched);
    CHECK(k[3].on && !k[4].on && k[0].detail == "the only Kvasir probe that answers a search",
          "a Kvasir probe by its serial number");
    CHECK(probeChoices(all, pick(Backend::jlink, ConnectBy::address)).size() == all.size(),
          "from an address: no way that has an only one");
    auto const refused = probeChoices(all, left, [](Backend b) {
        return b == Backend::probe ? "another chip" : "";
    });
    CHECK(refused[4].detail == "on USB - another chip" && refused[1].detail == "on USB",
          "a kind the printer cannot use is listed, and why");
}

// what is typed or chosen names a probe, its kind and its way
void probeNames() {
    std::vector<TargetPort::Probe> const all{usbJLink(), ipJLink(), foundKvasir(), usbKvasir()};
    ProbePick const                      onJLink{Backend::jlink, ConnectBy::usb, {}};
    auto const named = [&](std::string_view text) { return probeNamed(text, all, onJLink); };
    for(auto const& p : all) {
        CHECK(named(rowText(p)) == pickOf(p), "a row's own text: that probe");
    }
    CHECK(named("left") == pick(Backend::jlink, ConnectBy::usb, "123"), "a J-Link's nickname");
    CHECK(named("bench") == pick(Backend::probe, ConnectBy::search, "51000001"),
          "a Kvasir probe's name changes the kind");
    CHECK(named("0badf00d") == pick(Backend::probe, ConnectBy::usb, "0BADF00D"),
          "one on USB by its serial number, however it is typed");
    CHECK(named("away") == pick(Backend::jlink, ConnectBy::usb, "away"),
          "a name none has: tried the way chosen");
    CHECK(named("") == onJLink, "none: the only one there");

    // a serial number that is one of each kind: the kind chosen now
    auto twin         = usbJLink();
    twin.serialNumber = 51000001;
    std::vector<TargetPort::Probe> const both{twin, foundKvasir()};
    ProbePick const                      searched{Backend::probe, ConnectBy::search, {}};
    CHECK(probeNamed("51000001", both, searched)->backend == Backend::probe
            && probeNamed("51000001", both, onJLink)->backend == Backend::jlink,
          "each to its kind");
    CHECK(probeNamed(rowText(twin), both, searched) == pickOf(twin),
          "a row is never the other one");

    CHECK(!probeNamed("nobody", all, pick(Backend::probe, ConnectBy::usb)),
          "a Kvasir probe on USB has no name but its serial number");
    CHECK(probeNamed("away", all, pick(Backend::probe, ConnectBy::address))
            == pick(Backend::probe, ConnectBy::search, "away"),
          "from an address: a name is searched for");
}

// a tree of its own: dir/{a/, b.json, c.txt, .hidden/}
struct Tree {
    std::filesystem::path root;

    Tree()
      : root{std::filesystem::temp_directory_path()
             / fmt::format("uc_log_questions_{}",
                           ::getpid())} {
        std::filesystem::remove_all(root);
        std::filesystem::create_directories(root / "dir" / "a");
        std::filesystem::create_directories(root / "dir" / ".hidden");
        std::ofstream{root / "dir" / "b.json"} << "{}";
        std::ofstream{root / "dir" / "c.txt"} << "x";
    }

    Tree(Tree const&)            = delete;
    Tree& operator=(Tree const&) = delete;

    ~Tree() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
};

void paths() {
    Tree const tree;
    auto const dir = (tree.root / "dir").string();
    auto const all = pathChoices(dir + "/", ".json");
    CHECK_EQ(texts(all),
             (std::vector<std::string>{"📁 ..", "📁 a/", "📄 b.json"}),
             "up, the directories, the files that end in .json; none hidden, no other file");
    CHECK(all[0].value == tree.root.string() + "/", "up: the directory above by its own path");
    CHECK(all[0].into && all[1].into && all[1].value == dir + "/a/" && !all[2].into
            && all[2].value == dir + "/b.json",
          "a directory goes into it, a file answers with its path");
    CHECK_EQ(texts(pathChoices(dir, "")),
             (std::vector<std::string>{"📁 ..", "📁 a/"}),
             "a directory without its '/': what is in it; no files asked for");
    CHECK_EQ(texts(pathChoices(dir + "/b", ".json")),
             (std::vector<std::string>{"📄 b.json"}),
             "a part of a name: the entries starting with it");
    CHECK_EQ(texts(pathChoices(dir + "/.h", "")),
             (std::vector<std::string>{"📁 .hidden/"}),
             "the hidden ones for a part starting with a dot");
    CHECK(pathChoices((tree.root / "gone" / "x").string(), "").empty(),
          "a directory that is not there: nothing");
}

void symbolsAndTimes() {
    TargetInspector::Completions c;
    c.best = {
      {  "counter", 0x2000'0010, 4},
      {"count_max", 0x2000'0020, 2}
    };
    c.total      = 2;
    auto const s = symbolChoices(c, {"counter"});
    CHECK(s.size() == 2 && s[0].on && !s[1].on && s[0].value == "counter"
            && s[0].detail == "4 B @0x20000010 · watched",
          "the matches, a watched one ticked, its size and address");
    auto const t = timeChoices({
      {"a", 12.5},
      {"b",  3.0},
      {"c", 1e-6}
    });
    CHECK_EQ(texts(t),
             (std::vector<std::string>{"12.5 s", "3 s", "0.000001 s"}),
             "to the microsecond, without trailing zeros");
    CHECK(t[0].value == "12.5" && t[0].detail == "a", "the value parses as seconds");
}

}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               {"everyQuestionSaysWhat", everyQuestionSaysWhat},
                               {     "recentAndNumbers",      recentAndNumbers},
                               {            "addresses",             addresses},
                               {               "probes",                probes},
                               {           "probeNames",            probeNames},
                               {                "paths",                 paths},
                               {      "symbolsAndTimes",       symbolsAndTimes},
    });
}
