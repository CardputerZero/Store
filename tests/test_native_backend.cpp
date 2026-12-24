/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#include "json.hpp"
#include "../main/backend/appstore_package_stream.hpp"
#ifdef APPSTORE_NATIVE_IN_PROCESS_TEST
#include "appstore_native.hpp"
#include <thread>
namespace appstore { std::string native_test_sync_registry(const std::string &, const std::string &); }
#endif
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using json = nlohmann::json;
namespace fs = std::filesystem;
struct Result { int rc; std::string out; };
static fs::path root, binary;
static int checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::cerr << "FAIL " << __LINE__ << ": " #x "\n"; std::exit(1); } } while (0)

static void text(const fs::path &p, const std::string &s, mode_t mode = 0644) {
    fs::create_directories(p.parent_path()); std::ofstream f(p); f << s; f.close(); CHECK(f.good()); chmod(p.c_str(), mode);
}
static void save(const fs::path &p, const json &v) { text(p, v.dump(2) + "\n"); }
static json load(const fs::path &p) { std::ifstream f(p); json v; f >> v; return v; }
static bool has(const Result &r, const std::string &s) { return r.out.find(s) != std::string::npos; }

static Result call(std::initializer_list<std::string> args) {
    int fd[2]; CHECK(pipe(fd) == 0); pid_t pid = fork(); CHECK(pid >= 0);
    if (!pid) {
        close(fd[0]); dup2(fd[1], 1); dup2(fd[1], 2); close(fd[1]);
        std::vector<std::string> values{binary.string()}; values.insert(values.end(), args);
        std::vector<char *> argv; for (auto &v : values) argv.push_back(v.data()); argv.push_back(nullptr);
        execv(argv[0], argv.data()); _exit(127);
    }
    close(fd[1]); std::string out; char buf[4096]; ssize_t n;
    while ((n = read(fd[0], buf, sizeof(buf))) > 0) out.append(buf, n);
    close(fd[0]);
    int status; CHECK(waitpid(pid, &status, 0) == pid); return {WIFEXITED(status) ? WEXITSTATUS(status) : 255, out};
}
static void call_and_kill(std::initializer_list<std::string> args) {
    pid_t pid=fork(); CHECK(pid>=0);
    if (!pid) {
        std::vector<std::string> values{binary.string()}; values.insert(values.end(),args);
        std::vector<char *> argv; for(auto &v:values) argv.push_back(v.data()); argv.push_back(nullptr);
        execv(argv[0],argv.data()); _exit(127);
    }
    usleep(200000); CHECK(kill(pid,SIGKILL)==0); int status=0; CHECK(waitpid(pid,&status,0)==pid&&WIFSIGNALED(status));
}
static std::string tx(const Result &r) {
    std::istringstream lines(r.out); std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("PACKAGE_JOB\t", 0) == 0) {
            std::istringstream row(line); std::string f; std::vector<std::string> fields;
            while (std::getline(row, f, '\t')) fields.push_back(f);
            return fields.size() > 5 ? fields[5] : "";
        }
    }
    return "";
}
static json app(const std::string &id, const std::string &review) {
    json result={{"uuid",id},{"share_code",id=="a0d1f132-016d-54f3-9a46-9eda6c93fb0a"?"demo":"blocked"},{"title",id=="a0d1f132-016d-54f3-9a46-9eda6c93fb0a"?"Demo":"Blocked"},
      {"version","1.2.0"},{"review_status",review},{"featured",id=="a0d1f132-016d-54f3-9a46-9eda6c93fb0a"},{"categories",{"Utilities","Tools"}},
      {"i18n",{{"en",{{"title","Demo Local"},{"summary","Localized summary"}}},{"zh-CN",{{"title","演示"},{"summary","本地化摘要"}}}}},
      {"source",{{"repository","https://example.invalid/source"}}},
      {"description","Full detailed description"},
      {"icon","https://assets.invalid/"+id+".png"},
      {"app",{{"dependencies",{"lib-one","lib-two"}},{"applaunch",{{"desktop_entry","applications/demo.desktop"},{"exec","/usr/bin/demo-package"}}}}},
      {"permissions",{{"network",true},{"camera",id=="a0d1f132-016d-54f3-9a46-9eda6c93fb0a"},{"microphone",false}}},
      {"download",{{"type","deb"},{"package","demo-package"},{"url","https://example.invalid/demo.deb"},{"md5",getenv("FAKE_MD5")},{"size","42K"}}}};
    result["author"] = id == "a0d1f132-016d-54f3-9a46-9eda6c93fb0a"
        ? json{{"display_name", "Tester"}, {"github", "ignored-user"}}
        : json{{"github", "fallback-user"}, {"name", "ignored-name"}};
    return result;
}
static void fixture() {
    fs::create_directories(root/"bin"); fs::create_directories(root/"state"); fs::create_directories(root/"cache"); fs::create_directories(root/"root/applications");
    text(root/"demo.deb", "fake deb payload\n");
    std::string cmd="md5sum '"+(root/"demo.deb").string()+"'"; FILE *p=popen(cmd.c_str(),"r"); char md5[40]={}; CHECK(fgets(md5,sizeof(md5),p)); pclose(p); md5[32]=0; setenv("FAKE_MD5",md5,1);
    cmd="sha256sum '"+(root/"demo.deb").string()+"'"; FILE *s=popen(cmd.c_str(),"r"); char sha256[80]={}; CHECK(fgets(sha256,sizeof(sha256),s)); pclose(s); sha256[64]=0; setenv("FAKE_SHA256",sha256,1);
    save(root/"registry.json", {{"apps",{app("a0d1f132-016d-54f3-9a46-9eda6c93fb0a","approved"),app("7b3f9c2e-5a14-4d8b-9e61-0c4a2f8d7b13","pending")}}});
    text(root/"bin/curl", R"(#!/bin/sh
set -eu; out=; url=
while [ $# -gt 0 ]; do case "$1" in -o) out=$2;shift 2;; -A|--connect-timeout|--max-time|-C) shift 2;; -*) shift;; *) url=$1;shift;; esac; done
printf '%s\n' "$url" >> "$M5APPSTORE_CACHE_DIR/network.log"
[ "${FAKE_CURL_FAIL:-0}" = 0 ] || exit 22
case "$url" in
  https://cardputerzero.github.io/generated/registry.json*) outcome=${FAKE_DEFAULT_OUTCOME:-ok};;
  https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/packages/cn/registry.json*) outcome=${FAKE_CN_OUTCOME:-ok};;
  *) outcome=ok;;
esac
case "$outcome" in
  fail) exit 7;;
  invalid) printf '{invalid' > "$out"; exit 0;;
  bad) printf '{"error":"not a catalog"}' > "$out"; exit 0;;
  wrong-apps) printf '{"apps":{}}' > "$out"; exit 0;;
  bad-app) printf '{"apps":[{"uuid":42}]}' > "$out"; exit 0;;
  empty) printf '{"apps":[]}' > "$out"; exit 0;;
  slow) sleep 4;;
esac
[ -z "${FAKE_CURL_SLEEP:-}" ] || sleep "$FAKE_CURL_SLEEP"
marker="$M5APPSTORE_CACHE_DIR/network-drop-marker"
if [ "${FAKE_DROP_DURING_ASSETS:-0}" = 1 ] && [ -e "$marker" ]; then exit 7; fi
case "$url" in
  *demo.deb*) cp "$FAKE_DEB" "$out";;
  *.png*) [ -z "${FAKE_ASSET_SLEEP:-}" ] || sleep "$FAKE_ASSET_SLEEP"
          [ "${FAKE_ASSET_FAIL:-0}" = 0 ] || exit 22; printf 'fake icon' > "$out";;
  *) case "$url" in *oss-cn-shenzhen*) cp "${FAKE_CN_REGISTRY:-$FAKE_REGISTRY}" "$out";; *) cp "$FAKE_REGISTRY" "$out";; esac
     if [ "${FAKE_DROP_DURING_ASSETS:-0}" = 1 ]; then touch "$marker"; fi;;
esac
)",0755);
    text(root/"bin/dpkg-query", R"(#!/bin/sh
set -eu
if [ -n "${FAKE_DPKG_LOCALE_LOG:-}" ]; then printf '%s\n' "${LC_ALL:-}" >> "$FAKE_DPKG_LOCALE_LOG"; fi
if [ "$1" = -L ]; then [ "${FAKE_FILES_FAIL:-0}" = 0 ] || exit 2; printf '/usr/bin/demo-package\n/usr/share/APPLaunch/applications/demo.desktop\n'; exit; fi
if [ -n "${FAKE_DPKG_CALL_LOG:-}" ]; then printf '%s\n' "$*" >> "$FAKE_DPKG_CALL_LOG"; fi
# The catalog lists every package in one call: -f starts with ${Package} and no name is given.
p=; case "$2" in *'${Package}'*) p=$(printf 'demo-package\t');; esac
case "${FAKE_DPKG_MODE:-absent}" in installed) printf '%s%s\t%s\n' "$p" "${FAKE_STATUS:-ii }" "${FAKE_VERSION:-1.2.0}";; un) printf '%sun \t0.1.0\n' "$p";; localized-absent) [ -z "$p" ] || exit 0; printf 'dpkg-query: 没有找到与 demo-package 相匹配的软件包\n' >&2; exit 1;; error) echo 'database error' >&2;exit 2;; *) [ -z "$p" ] || exit 0; echo 'no packages found matching' >&2;exit 1;; esac
)",0755);
    text(root/"bin/dpkg-deb", R"(#!/bin/sh
case "$3" in Package) echo "${FAKE_DEB_PACKAGE:-demo-package}";; Version) echo "${FAKE_DEB_VERSION:-1.2.0}";; Pre-Depends|Depends) echo -n "${FAKE_DEPENDS:-}";; *) exit 1;; esac
)",0755);
    std::string path=(root/"bin").string()+":"+getenv("PATH"); setenv("PATH",path.c_str(),1);
    setenv("FAKE_DEB",(root/"demo.deb").c_str(),1); setenv("FAKE_REGISTRY",(root/"registry.json").c_str(),1);
    setenv("M5APPSTORE_STATE_DIR",(root/"state").c_str(),1); setenv("M5APPSTORE_CACHE_DIR",(root/"cache").c_str(),1);
    setenv("M5APPSTORE_APP_ROOT",(root/"root").c_str(),1); setenv("M5APPSTORE_HTTP_TRANSPORT","curl",1);
    setenv("M5APPSTORE_LOCALE","en",1);
    setenv("M5APPSTORE_INSTALL_REPORT_URL","",1);
    setenv("TZ","Asia/Tokyo",1);
}
static void registry_cases() {
    CHECK(has(call({"--regions"}),"REGION\tauto\tAuto"));
    CHECK(call({"--set-region","moon"}).rc!=0); CHECK(call({"--set-region","CN"}).rc==0);
    CHECK(has(call({"--registry-config"}),"CONFIG\tCN\tCN\t1")); CHECK(call({"--set-region","default"}).rc==0);
    Result s=call({"--sync"}); CHECK(s.rc==0&&has(s,"SYNC\t1\t0\t0\t2"));
    const fs::path dpkg_calls=root/"state/dpkg-calls.log"; fs::remove(dpkg_calls);
    setenv("FAKE_DPKG_CALL_LOG",dpkg_calls.c_str(),1);
    Result sum=call({"--summary"}); CHECK(has(sum,"META\t1\t2 apps/1 registries"));
    unsetenv("FAKE_DPKG_CALL_LOG");
    { std::ifstream calls(dpkg_calls); std::string line; int count=0; while (std::getline(calls,line)) if (line.rfind("-",0)==0) ++count; // -f ends in a newline
      CHECK(count==1); } // One dpkg-query for the whole catalog, not one per app.
    CHECK(has(sum,"CAT\tAll\nCAT\tInstalled\nCAT\tUtilities\nCAT\tTools\n"));
    CHECK(!has(sum,"CAT\tRecommended\n"));
    CHECK(has(sum,"APP\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\tDemo Local\t1.2.0\tUtilities\t0\t1\t"));
    CHECK(has(sum,"APP\t7b3f9c2e-5a14-4d8b-9e61-0c4a2f8d7b13\tDemo Local\t1.2.0\tUtilities\t0\t0\t"));
    CHECK(has(sum,"\tapproved\t1\t")); CHECK(has(sum,"\tpending\t0\t"));
    CHECK(has(sum,"\tTester\thttps://example.invalid/source\t"));
    CHECK(has(sum,"Localized summary\\nFull detailed description"));
    // Screenshot count, then the permissions bit set: network (1) and camera (4).
    CHECK(has(sum,"\tdemo-package\t0\t5"));
    const json original_registry = load(root/"registry.json");
    json legacy_categories = original_registry;
    legacy_categories["apps"][0]["categories"].push_back("Recommended");
    save(root/"registry.json", legacy_categories);
    CHECK(call({"--sync"}).rc==0);
    Result legacy_summary=call({"--summary"});
    CHECK(!has(legacy_summary,"CAT\tRecommended\n"));
    CHECK(has(legacy_summary,"\tUtilities\x1fTools\x1fRecommended\t"));
    save(root/"registry.json", original_registry);
    CHECK(call({"--clear-registry-cache"}).rc==0);
    setenv("FAKE_DROP_DURING_ASSETS","1",1);
    Result dropped=call({"--sync"});
    CHECK(has(dropped,"SYNC\t1\t0\t0\t2\tCatalog synced"));
    unsetenv("FAKE_DROP_DURING_ASSETS");
    fs::remove(root/"cache/network-drop-marker");
    CHECK(has(call({"--sync"}),"SYNC\t1\t0\t0\t2"));
    CHECK(call({"--clear-registry-cache"}).rc==0);
    setenv("FAKE_ASSET_FAIL","1",1);
    CHECK(has(call({"--sync"}),"SYNC\t1\t0\t0\t2\tCatalog synced"));
    unsetenv("FAKE_ASSET_FAIL");
    CHECK(has(call({"--sync"}),"SYNC\t1\t0\t0\t2"));
    setenv("M5APPSTORE_LOCALE","zh_CN.UTF-8",1); CHECK(has(call({"--summary"}),"APP\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\t演示")); setenv("M5APPSTORE_LOCALE","en",1);
    Result author_summary=call({"--summary"});
    CHECK(has(author_summary,"\tTester\t"));
    CHECK(has(author_summary,"\tfallback-user\t"));
    CHECK(!has(author_summary,"\tignored-user\t"));
    CHECK(!has(author_summary,"\tignored-name\t"));
    json registry_with_repo_author = load(root/"registry.json");
    json repo_author_app = app("c4e8a1d7-3f62-4b90-8a5e-6d2c9f1b4e73", "approved");
    repo_author_app["author"] = json::object();
    repo_author_app.erase("source");
    repo_author_app["source_repo"] = "https://github.com/repo-owner/example";
    registry_with_repo_author["apps"].push_back(repo_author_app);
    save(root/"registry.json", registry_with_repo_author);
    CHECK(call({"--sync"}).rc==0);
    CHECK(has(call({"--summary"}),"\trepo-owner\t"));
    registry_with_repo_author["apps"].erase(
        registry_with_repo_author["apps"].end() - 1);
    save(root/"registry.json", registry_with_repo_author);
    CHECK(call({"--sync"}).rc==0);
    CHECK(has(call({"--registries"}),"\tok\t2\t")); setenv("FAKE_CURL_FAIL","1",1);
    CHECK(has(call({"--sync"}),"SYNC\t0\t1\t0\t2")); CHECK(has(call({"--summary"}),"WARN\tRegistry offline")); unsetenv("FAKE_CURL_FAIL");
    const json original_config = load(root/"state/registries.json");
    text(root/"cache/network.log", "");
    for (const char *command : {"--add-registry", "--edit-registry", "--remove-registry", "--enable-registry", "--disable-registry"}) {
        Result rejected = call({command,"https://custom.invalid/registry.json","https://new.invalid/registry.json"});
        CHECK(rejected.rc!=0 && has(rejected,"custom registries are not supported"));
        CHECK(load(root/"state/registries.json")==original_config);
    }
    CHECK(fs::file_size(root/"cache/network.log")==0);
    CHECK(call({"--remove-registry","https://cardputerzero.github.io/generated/registry.json"}).rc!=0);
    json cfg={{"region","default"},{"active_region","default"},{"registries",{{{"name","Custom"},{"url","https://custom.invalid/registry.json"},{"enabled",false}}}}};
    Result imported = call({"--replace-registry-config",cfg.dump()});
    CHECK(imported.rc==0 && has(imported,"CONFIG\tdefault\tdefault\t1") && !has(imported,"Custom"));
    CHECK(call({"--replace-registry-config","{"}).rc!=0);
    fs::path c=root/"state/registries.json"; chmod(c.c_str(),0640); CHECK(call({"--set-region","CN"}).rc==0); struct stat st{}; CHECK(!stat(c.c_str(),&st)&&(st.st_mode&0777)==0640);
    CHECK(call({"--set-region","default"}).rc==0); CHECK(call({"--sync"}).rc==0);
}
static std::vector<std::string> catalog_requests() {
    std::ifstream input(root/"cache/network.log");
    std::vector<std::string> requests;
    std::string line;
    while (std::getline(input, line)) {
        if (line.find("registry.json") != std::string::npos) requests.push_back(line.substr(0, line.find('?')));
    }
    return requests;
}
static void source_selection_cases() {
    const std::string github="https://cardputerzero.github.io/generated/registry.json";
    const std::string oss="https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/packages/cn/registry.json";
    auto sync = [&]() { text(root/"cache/network.log", ""); return call({"--sync"}); };
    auto selected = [&](const std::string &mode, const std::string &active) {
        Result result=call({"--registry-config"});
        CHECK(result.rc==0 && has(result,"CONFIG\t"+mode+"\t"+active+"\t1\n"));
        CHECK(has(result,"CONFIG_REG\t0\tCardputerZero Hub"));
        CHECK(has(result,(active=="CN"?oss:github)+"\t1\t1\t"+active));
        CHECK(!has(result,"CONFIG_REG\t1"));
    };
    for (const std::string mode : {"auto", "default", "CN"}) {
        for (const json &active : {json("CN"), json("default"), json("moon"), json(12), json(nullptr)}) {
            json legacy={{"region",mode},{"active_region",active},
                {"registries",json::array({{{"url",github},{"enabled",false},{"name","Spoofed"}},
                    {{"url",oss},{"builtin",true}},{{"url","https://custom.invalid/x"},{"enabled",true}},42})}};
            const std::string expected=mode=="auto" ? (active=="CN"?"CN":"default") : mode;
            save(root/"state/registries.json",legacy);
            selected(mode,expected);
            CHECK(call({"--replace-registry-config",legacy.dump()}).rc==0);
            selected(mode,expected);
            json normalized=load(root/"state/registries.json");
            CHECK(normalized["registries"].size()==1 && normalized["registries"][0]["enabled"]==true);
        }
    }
    for (const json &mode : {json("moon"),json(42),json(nullptr)}) {
        json legacy={{"region",mode},{"active_region","moon"},{"registries",nullptr}};
        save(root/"state/registries.json",legacy); selected("auto","default");
        CHECK(call({"--replace-registry-config",legacy.dump()}).rc==0); selected("auto","default");
    }
    CHECK(call({"--replace-registry-config","[]"}).rc!=0);
    json cn_app=app("9f2d6c8a-1e47-4a53-b8c0-7d3e1a9f5c24","approved"); cn_app["icon"]="";
    save(root/"cn-registry.json",{{"apps",{cn_app}}});
    setenv("FAKE_CN_REGISTRY",(root/"cn-registry.json").c_str(),1);
    CHECK(call({"--set-region","auto"}).rc==0);
    CHECK(has(sync(),"SYNC\t1\t0\t0\t2"));
    CHECK(catalog_requests()==std::vector<std::string>{github}); selected("auto","default");

    setenv("FAKE_DEFAULT_OUTCOME","fail",1);
    CHECK(has(sync(),"SYNC\t1\t0\t0\t1"));
    CHECK((catalog_requests()==std::vector<std::string>{github,oss})); selected("auto","CN");
    Result summary=call({"--summary"}); CHECK(has(summary,"APP\t9f2d6c8a-1e47-4a53-b8c0-7d3e1a9f5c24") && !has(summary,"APP\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a"));
    setenv("FAKE_CN_OUTCOME","fail",1);
    Result offline=sync(); CHECK(offline.rc!=0 && has(offline,"SYNC\t0\t1\t0\t1\tNo registry could be reached"));
    CHECK((catalog_requests()==std::vector<std::string>{github,oss})); selected("auto","CN");
    CHECK(has(call({"--summary"}),"WARN\tRegistry offline"));
    CHECK(call({"--clear-registry-cache"}).rc==0);
    CHECK(has(sync(),"SYNC\t0\t0\t1\t0\tNo registry could be reached"));
    CHECK(has(sync(),"SYNC\t0\t0\t1\t0\tNo registry could be reached"));
    unsetenv("FAKE_CN_OUTCOME");
    for (const char *bad : {"invalid", "bad", "wrong-apps", "bad-app"}) {
        setenv("FAKE_DEFAULT_OUTCOME",bad,1);
        CHECK(has(sync(),"SYNC\t1\t0\t0\t1"));
        CHECK((catalog_requests()==std::vector<std::string>{github,oss})); selected("auto","CN");
    }
    setenv("FAKE_DEFAULT_OUTCOME","empty",1);
    CHECK(has(sync(),"SYNC\t1\t0\t0\t0")); selected("auto","default");
    CHECK(catalog_requests()==std::vector<std::string>{github});
    unsetenv("FAKE_DEFAULT_OUTCOME");
    CHECK(has(sync(),"SYNC\t1\t0\t0\t2")); selected("auto","default");
    CHECK(catalog_requests()==std::vector<std::string>{github});
    const json original_catalog=load(root/"registry.json");
    json malformed_artwork=original_catalog;
    malformed_artwork["apps"][0]["assets"]=42;
    malformed_artwork["apps"][0]["icon"]=false;
    save(root/"registry.json",malformed_artwork);
    CHECK(has(sync(),"SYNC\t1\t0\t0\t2")); selected("auto","default");
    CHECK(catalog_requests()==std::vector<std::string>{github});
    save(root/"registry.json",original_catalog);

    CHECK(call({"--set-region","default"}).rc==0);
    setenv("FAKE_DEFAULT_OUTCOME","fail",1);
    CHECK(has(sync(),"SYNC\t0\t1\t0\t2"));
    CHECK(catalog_requests()==std::vector<std::string>{github}); selected("default","default");
    CHECK(call({"--set-region","CN"}).rc==0);
    CHECK(has(sync(),"SYNC\t1\t0\t0\t1"));
    CHECK(catalog_requests()==std::vector<std::string>{oss}); selected("CN","CN");
    unsetenv("FAKE_DEFAULT_OUTCOME"); setenv("FAKE_CN_OUTCOME","bad",1);
    CHECK(has(sync(),"SYNC\t0\t1\t0\t1"));
    CHECK(catalog_requests()==std::vector<std::string>{oss}); selected("CN","CN");
    unsetenv("FAKE_CN_OUTCOME");

    CHECK(call({"--set-region","auto"}).rc==0);
    setenv("FAKE_DEFAULT_OUTCOME","slow",1); setenv("M5APPSTORE_CATALOG_TIMEOUT","1",1);
    const auto started=std::chrono::steady_clock::now();
    CHECK(has(sync(),"SYNC\t1\t0\t0\t1"));
    CHECK(std::chrono::steady_clock::now()-started < std::chrono::seconds(4));
    CHECK((catalog_requests()==std::vector<std::string>{github,oss})); selected("auto","CN");
    unsetenv("FAKE_DEFAULT_OUTCOME"); unsetenv("M5APPSTORE_CATALOG_TIMEOUT");
    CHECK(call({"--clear-registry-cache"}).rc==0);
    setenv("FAKE_DROP_DURING_ASSETS","1",1);
    CHECK(has(sync(),"SYNC\t1\t0\t0\t2"));
    CHECK(catalog_requests()==std::vector<std::string>{github}); selected("auto","default");
    unsetenv("FAKE_DROP_DURING_ASSETS"); fs::remove(root/"cache/network-drop-marker");
    unsetenv("FAKE_CN_REGISTRY");
    CHECK(call({"--set-region","default"}).rc==0); CHECK(has(sync(),"SYNC\t1\t0\t0\t2"));
}
#ifdef APPSTORE_NATIVE_IN_PROCESS_TEST
static void wait_for_request(const std::string &needle) {
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while (std::chrono::steady_clock::now()<deadline) {
        std::ifstream input(root/"cache/network.log");
        std::string line;
        while (std::getline(input,line)) if (line.find(needle)!=std::string::npos) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(false);
}
static void concurrent_sync_cases() {
    for (int change=0; change<3; ++change) {
        CHECK(call({"--set-region","auto"}).rc==0);
        text(root/"cache/network.log", "");
        setenv("FAKE_DEFAULT_OUTCOME","slow",1);
        Result result;
        std::thread sync([&]() { result.out=appstore::native_backend_capture({"--sync"}, &result.rc); });
        wait_for_request("github.io");
        Result busy;
        busy.out=appstore::native_backend_capture({"--sync"}, &busy.rc);
        CHECK(busy.rc!=0 && has(busy,"sync already running"));
        CHECK(call({"--sync"}).rc!=0);
        if (change==0) {
            int rc=1;
            appstore::native_backend_capture({"--set-region","CN"}, &rc); CHECK(rc==0);
        } else if (change==1) {
            CHECK(call({"--set-region","CN"}).rc==0);
        } else {
            CHECK(call({"--set-region","CN"}).rc==0);
            CHECK(call({"--set-region","auto"}).rc==0);
            CHECK(call({"--replace-registry-config", "{\"region\":\"auto\",\"active_region\":\"default\"}"}).rc==0);
        }
        sync.join();
        CHECK(result.rc!=0 && has(result,"superseded"));
        CHECK(has(call({"--registry-config"}),change==2 ? "CONFIG\tauto\tdefault\t1" : "CONFIG\tCN\tCN\t1"));
        unsetenv("FAKE_DEFAULT_OUTCOME");
    }
    CHECK(call({"--clear-registry-cache"}).rc==0);
    CHECK(call({"--set-region","CN"}).rc==0);
    CHECK(call({"--sync"}).rc==0);
    CHECK(call({"--set-region","auto"}).rc==0);
    fs::remove_all(root/"cache/icons"); fs::create_directories(root/"cache/icons");
    text(root/"cache/network.log", ""); setenv("FAKE_ASSET_SLEEP","4",1);
    Result result;
    std::thread sync([&]() { result.out=appstore::native_backend_capture({"--sync"}, &result.rc); });
    wait_for_request(".png");
    CHECK(has(call({"--registry-config"}),"CONFIG\tauto\tCN\t1"));
    appstore::native_request_sync_cancel();
    int busy_rc=0;
    appstore::native_backend_capture({"--sync"},&busy_rc); CHECK(busy_rc!=0);
    sync.join();
    CHECK(result.rc!=0 && has(result,"Sync cancelled"));
    CHECK(has(call({"--registry-config"}),"CONFIG\tauto\tCN\t1"));
    CHECK(has(call({"--summary"}),"APP\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a"));
    CHECK(has(call({"--registries"}),"aliyuncs.com/packages/cn/registry.json\tcached\t2"));
    unsetenv("FAKE_ASSET_SLEEP");
    CHECK(call({"--sync"}).rc==0);
    CHECK(has(call({"--registry-config"}),"CONFIG\tauto\tdefault\t1"));
}
static void optional_metadata_cases() {
    const json index=load(root/"registry.json");
    for (const json &bad : {json{{"apps", {{{"uuid",42}}}}}, json{{"apps",42}},
                           json{{"apps", {{{"uuid","extra"},{"featured",42}},{{"uuid","other"}}}}}}) {
        save(root/"registry.json",bad);
        json record=json::parse(appstore::native_test_sync_registry("https://metadata.invalid/catalog", index.dump()));
        CHECK(record["status"]=="ok" && record["index"]==index && record["full"]==json::object());
        // Feed the persisted result through the normal summary/merge path.
        CHECK(call({"--set-region","default"}).rc==0);
        for (const auto &entry : fs::directory_iterator(root/"cache")) {
            if (entry.path().filename().string().rfind("registry-",0)!=0) continue;
            json cached=load(entry.path());
            if (cached.value("url","")=="https://cardputerzero.github.io/generated/registry.json") {
                record["url"]=cached["url"]; save(entry.path(),record); break;
            }
        }
        Result summary=call({"--summary"}); CHECK(summary.rc==0 && has(summary,"APP\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a"));
    }
    save(root/"registry.json",index);
    CHECK(call({"--sync"}).rc==0);
}
static void cancellation_cases() {
    CHECK(call({"--set-region","auto"}).rc==0);
    text(root/"cache/network.log", "");
    setenv("FAKE_DEFAULT_OUTCOME","slow",1);
    Result result;
    std::thread sync([&]() { result.out=appstore::native_backend_capture({"--sync"}, &result.rc); });
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while (fs::file_size(root/"cache/network.log")==0 && std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(fs::file_size(root/"cache/network.log")>0);
    const auto cancelled=std::chrono::steady_clock::now();
    appstore::native_request_sync_cancel();
    sync.join();
    CHECK(std::chrono::steady_clock::now()-cancelled < std::chrono::seconds(2));
    CHECK(result.rc!=0 && has(result,"Sync cancelled"));
    CHECK(catalog_requests().size()==1);
    CHECK(appstore::native_backend_capture({"--sync-status"},nullptr).find("cancelled")!=std::string::npos);
    unsetenv("FAKE_DEFAULT_OUTCOME");
    int rc=1;
    CHECK(appstore::native_backend_capture({"--sync"},&rc).find("SYNC\t1\t0\t0\t2")!=std::string::npos && rc==0);
    CHECK(call({"--set-region","default"}).rc==0);
}
#endif
static void region_detection_cases() {
    const std::string github="https://cardputerzero.github.io/generated/registry.json";
    const std::string oss="https://cardputer-zero-repo.oss-cn-shenzhen.aliyuncs.com/packages/cn/registry.json";
    auto expect_source=[&](const char *zone, const std::string &expected) {
        setenv("TZ",zone,1);
        text(root/"cache/network.log","");
        CHECK(call({"--sync"}).rc==0);
        CHECK(catalog_requests()==std::vector<std::string>{expected});
    };
    // Chinese IANA zone names select the CN mirror, including the backward
    // aliases and the zoneinfo path form.
    CHECK(call({"--set-region","auto"}).rc==0);
    for (const char *zone : {"Asia/Shanghai","Asia/Chongqing","Asia/Harbin",
                             "Asia/Urumqi","Asia/Kashgar","Asia/Hong_Kong","Asia/Macau","PRC"})
        expect_source(zone,oss);
    setenv("TZ",":/usr/share/zoneinfo/Asia/Shanghai",1);
    text(root/"cache/network.log","");
    CHECK(call({"--sync"}).rc==0);
    CHECK(catalog_requests()==std::vector<std::string>{oss});
    // Other UTC+08:00 zones are not China and keep using GitHub, as does the
    // fixed Etc/GMT-8 zone written by the OOBE for the UTC+08:00 offset.
    for (const char *zone : {"Asia/Singapore","Australia/Perth","Etc/GMT-8","Asia/Tokyo","UTC"})
        expect_source(zone,github);
    CHECK(has(call({"--regions"}),"REGION\tauto\tAuto\t"+github+"\tdefault"));
    // Explicit regions stay pinned regardless of the local timezone.
    setenv("TZ","Asia/Shanghai",1);
    CHECK(call({"--set-region","default"}).rc==0);
    text(root/"cache/network.log","");
    CHECK(call({"--sync"}).rc==0);
    CHECK(catalog_requests()==std::vector<std::string>{github});
    setenv("TZ","Asia/Tokyo",1);
    CHECK(call({"--set-region","CN"}).rc==0);
    text(root/"cache/network.log","");
    CHECK(call({"--sync"}).rc==0);
    CHECK(catalog_requests()==std::vector<std::string>{oss});
    // Restore the non-CN/auto baseline used by later cases.
    setenv("TZ","Asia/Tokyo",1);
    CHECK(call({"--set-region","auto"}).rc==0);
    CHECK(call({"--sync"}).rc==0);
}
static void plan_cases() {
    Result p=call({"--plan","demo"}); CHECK(p.rc==0&&has(p,"PLAN\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\tDemo Local\t1.2.0\t42K")); CHECK(has(p,"lib-one,lib-two"));
    CHECK(call({"--plan","blocked"}).rc!=0); CHECK(call({"--plan","missing"}).rc!=0);
}
static void package_stream_cases() {
    using appstore::package_stream::ProgressUpdate;
    using appstore::package_stream::parse_progress_line;
    const ProgressUpdate dl=parse_progress_line("dlstatus:1:42:Fetching http://deb.invalid/lib.deb");
    CHECK(dl.recognized&&!dl.error&&dl.phase=="dependencies"&&dl.percent==42);
    CHECK(dl.message=="Downloading dependencies: Fetching http://deb.invalid/lib.deb");
    CHECK(appstore::package_stream::format_progress_line(dl)==
          "PROGRESS\tdependencies\t0\t0\t42\tDownloading dependencies: Fetching http://deb.invalid/lib.deb\n");
    const ProgressUpdate pm=parse_progress_line("pmstatus:flint:73:Setting up flint (1.0)");
    CHECK(pm.recognized&&pm.phase=="package-manager"&&pm.percent==73&&pm.message=="Setting up flint (1.0)");
    CHECK(appstore::package_stream::format_progress_line(pm)==
          "PROGRESS\tpackage-manager\t0\t0\t73\tSetting up flint (1.0)\n");
    const ProgressUpdate bad_pct=parse_progress_line("pmstatus:flint:oops:Working");
    CHECK(bad_pct.recognized&&bad_pct.percent==-1&&bad_pct.message=="Working");
    CHECK(parse_progress_line("dlstatus:1:120:done").percent==100);
    const ProgressUpdate dl_float=parse_progress_line("dlstatus:1:9.05654:Downloading file 1 of 3");
    CHECK(dl_float.recognized&&dl_float.percent==9&&
          dl_float.message=="Downloading dependencies: Downloading file 1 of 3");
    CHECK(parse_progress_line("pmerror: /tmp/x.deb : 75% : trying to overwrite").error);
    CHECK(parse_progress_line("pmconffile:conffile:10:prompt").recognized==false);
    for (const char *line : {"Get:1 http://deb.invalid bookworm/main arm64 flint arm64 1.0",
                             "Unpacking flint (1.0) over (0.9)",
                             "Setting up flint (1.0)",
                             "Removing demo-package ...",
                             "Preparing to unpack .../flint_1.0_arm64.deb ..."}) {
        const ProgressUpdate ordinary=parse_progress_line(line);
        CHECK(ordinary.recognized&&ordinary.percent==-1&&ordinary.phase==
              (std::string(line).rfind("Get:",0)==0 ? "dependencies" : "package-manager"));
    }
    CHECK(parse_progress_line("E: Sub-process /usr/bin/dpkg returned an error code (1)").error);
    CHECK(parse_progress_line("dpkg: error processing package flint").error);
    CHECK(!parse_progress_line("Reading package lists...").recognized);
    CHECK(appstore::package_stream::timeout_failure_message(3600)==
          "package manager timed out after 3600 seconds; it was stopped before completion");
    const std::string truncated=appstore::package_stream::truncate_error_line(std::string(300,'x'));
    CHECK(truncated.size()==203&&truncated.substr(200)=="...");
    CHECK(appstore::package_stream::failure_message(100,"E: boom")==
          "package manager failed with exit code 100: E: boom");
    // Real subprocess coverage for the stream runner (no root required).
    std::vector<std::string> lines; int rc=0; int heartbeats=0;
    rc=appstore::package_stream::run_streaming_command(
        {"/bin/sh","-c","printf 'Unpacking demo-package'; exit 3"}, 10,
        [&](const std::string &line){ lines.push_back(line); }, nullptr);
    CHECK(rc==3&&lines.size()==1&&lines[0]=="Unpacking demo-package");
    lines.clear();
    rc=appstore::package_stream::run_streaming_command(
        {"/bin/sh","-c","i=0; while [ $i -lt 400 ]; do printf 'line %s\\n' $i; i=$((i+1)); done; exit 0"}, 20,
        [&](const std::string &line){ lines.push_back(line); }, nullptr);
    CHECK(rc==0&&lines.size()==400&&lines.back()=="line 399");
    const auto timeout_started=std::chrono::steady_clock::now();
    rc=appstore::package_stream::run_streaming_command(
        {"/bin/sh","-c","exec sleep 30"}, 1, [](const std::string &){}, nullptr);
    CHECK(rc==124&&std::chrono::steady_clock::now()-timeout_started<std::chrono::seconds(6));
    rc=appstore::package_stream::run_streaming_command(
        {"/bin/sh","-c","trap '' TERM; sleep 30"}, 1, [](const std::string &){}, nullptr);
    CHECK(rc==124);
    // A child that closes its stdio but keeps running must still hit the
    // deadline instead of blocking the helper forever.
    const auto closed_started=std::chrono::steady_clock::now();
    rc=appstore::package_stream::run_streaming_command(
        {"/bin/sh","-c","exec >/dev/null 2>&1; sleep 30"}, 1, [](const std::string &){}, nullptr);
    CHECK(rc==124&&std::chrono::steady_clock::now()-closed_started<std::chrono::seconds(6));
    rc=appstore::package_stream::run_streaming_command(
        {"/bin/sh","-c","printf 'dlstatus:1:5:download\\n'; sleep 6; exit 0"}, 10,
        [](const std::string &){}, [&](){ ++heartbeats; });
    CHECK(rc==0&&heartbeats>=1);
    // Fake apt-get output through the same parse/format path the helper uses.
    std::string progress_output; int errors=0;
    rc=appstore::package_stream::run_streaming_command(
        {"/bin/sh","-c","printf 'dlstatus:1:10:Connecting\\npmstatus:flint:40:Unpacking flint\\nUnpacking flint (1.0)\\nE: boom\\n'; exit 1"}, 10,
        [&](const std::string &line){
            const ProgressUpdate update=parse_progress_line(line);
            if (update.error) { ++errors; return; }
            if (update.recognized) progress_output+=appstore::package_stream::format_progress_line(update);
        }, nullptr);
    CHECK(rc==1&&errors==1);
    CHECK(progress_output.find("PROGRESS\tdependencies\t0\t0\t10\tDownloading dependencies: Connecting\n")!=std::string::npos);
    CHECK(progress_output.find("PROGRESS\tpackage-manager\t0\t0\t40\tUnpacking flint\n")!=std::string::npos);
    CHECK(progress_output.find("PROGRESS\tpackage-manager\t0\t0\t-1\tUnpacking flint (1.0)\n")!=std::string::npos);
    int cancel_polls = 0;
    const auto cancel_started = std::chrono::steady_clock::now();
    rc = appstore::package_stream::run_streaming_command(
        {"/bin/sh", "-c", "exec sleep 30"}, 20,
        [](const std::string &){}, nullptr,
        [&]() { return ++cancel_polls >= 2; });
    CHECK(rc == -2);
    CHECK(std::chrono::steady_clock::now() - cancel_started < std::chrono::seconds(6));
}
static void complete(const fs::path &p) { json v=load(p);v["helper_completed"]=true;save(p,v); }
static json pending_job(const std::string &id, bool previously_installed=false, const std::string &previous_version="") {
    return {{"schema_version",2},{"transaction_id",id},{"action","install"},{"app_id","a0d1f132-016d-54f3-9a46-9eda6c93fb0a"},
      {"package","demo-package"},{"previously_installed",previously_installed},{"previous_version",previous_version},
      {"expected_package_version","1.2.0"},{"deb_path",(root/"cache/downloads/cached-demo.deb").string()},
      {"helper_completed",false},{"app_snapshot",app("a0d1f132-016d-54f3-9a46-9eda6c93fb0a","approved")}};
}
static void package_cases() {
    fs::path pending=root/"state/pending-package.json", installed=root/"state/installed.json";
    setenv("FAKE_DPKG_MODE","absent",1); Result prep=call({"--prepare-package","install","demo"}); std::string id=tx(prep);
    CHECK(prep.rc==0&&!id.empty()&&fs::exists(pending)); json j=load(pending); CHECK(j["previously_installed"]==false&&j["expected_package_version"]=="1.2.0");
    CHECK(call({"--repair-package-transaction","7b3f9c2e-5a14-4d8b-9e61-0c4a2f8d7b13"}).rc!=0&&fs::exists(pending));
    Result repaired=call({"--repair-package-transaction","a0d1f132-016d-54f3-9a46-9eda6c93fb0a"});
    CHECK(repaired.rc==0&&has(repaired,"PACKAGE_REPAIRED\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a")&&!fs::exists(pending));
    // Regression: dpkg-query exits 1 with a Chinese diagnostic under zh_CN.
    // The backend must treat rc==1 as "not installed" without reading the text,
    // and the child process must run with LC_ALL=C.
    fs::remove(root/"state/dpkg-locale.log");
    setenv("FAKE_DPKG_LOCALE_LOG",(root/"state/dpkg-locale.log").c_str(),1);
    setenv("FAKE_DPKG_MODE","localized-absent",1);
    Result localized=call({"--prepare-package","install","demo"});
    CHECK(localized.rc==0&&has(localized,"PACKAGE_JOB\tinstall")&&fs::exists(pending));
    { std::ifstream locale_log(root/"state/dpkg-locale.log"); std::string first;
      CHECK(std::getline(locale_log,first)&&first=="C"); }
    unsetenv("FAKE_DPKG_LOCALE_LOG"); setenv("FAKE_DPKG_MODE","absent",1);
    fs::remove(pending);
    fs::create_directories(root/"cache/downloads");
    fs::copy_file(root/"demo.deb", root/"cache/downloads/cached-demo.deb",
                  fs::copy_options::overwrite_existing);
    save(pending, pending_job("conflict"));
    setenv("FAKE_DPKG_MODE","installed",1); setenv("FAKE_VERSION","9.9.0",1);
    Result conflict=call({"--prepare-package","install","blocked"});
    CHECK(conflict.rc!=0&&has(conflict,"PENDING_CONFLICT\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\tinstall\tdemo-package"));
    repaired=call({"--repair-package-transaction","a0d1f132-016d-54f3-9a46-9eda6c93fb0a"});
    CHECK(repaired.rc==0&&has(repaired,"PACKAGE_REPAIR_READY\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\tdemo-package")&&fs::exists(pending));
    CHECK(!load(pending).value("helper_completed",true));
    Result recovered_retry=call({"--prepare-package","install","demo"});
    CHECK(recovered_retry.rc==0&&tx(recovered_retry)=="conflict"&&
          has(recovered_retry,"PACKAGE_JOB\trepair\tdemo-package"));
    fs::remove(pending); unsetenv("FAKE_VERSION"); setenv("FAKE_DPKG_MODE","absent",1);
    prep=call({"--prepare-package","install","demo"}); id=tx(prep);
    CHECK(prep.rc==0&&!id.empty()&&fs::exists(pending));
    Result retry=call({"--prepare-package","install","demo"}); CHECK(retry.rc==0&&tx(retry)==id);
    CHECK(call({"--finalize-package","install","demo","wrong"}).rc!=0);
    CHECK(call({"--finalize-package","install","demo",id}).rc!=0&&fs::exists(pending)); complete(pending);
    setenv("FAKE_DPKG_MODE","installed",1); Result done=call({"--finalize-package","install","demo",id}); CHECK(done.rc==0&&has(done,"PACKAGE_RESULT\tinstall\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\tdemo-package\t1.2.0"));
    CHECK(!fs::exists(pending)&&load(installed)["a0d1f132-016d-54f3-9a46-9eda6c93fb0a"]["files"].size()==2); CHECK(call({"--finalize-package","install","demo",id}).rc==0);
    Result un=call({"--prepare-package","uninstall","demo"}); std::string uid=tx(un); CHECK(un.rc==0&&!uid.empty()); complete(pending);setenv("FAKE_DPKG_MODE","absent",1);
    CHECK(call({"--finalize-package","uninstall","demo",uid}).rc==0); CHECK(!load(installed).contains("a0d1f132-016d-54f3-9a46-9eda6c93fb0a")); CHECK(call({"--finalize-package","uninstall","demo",uid}).rc==0);
    fs::copy_file(root/"demo.deb",root/"cache/downloads/cached-demo.deb",fs::copy_options::overwrite_existing);
    save(pending,pending_job("idle"));
    CHECK(call({"--summary"}).rc==0&&fs::exists(pending));
    CHECK(tx(call({"--prepare-package","install","demo"}))=="idle"); fs::remove(pending);
    save(pending,pending_job("unknown-query")); setenv("FAKE_DPKG_MODE","error",1);
    CHECK(call({"--summary"}).rc==0&&fs::exists(pending)); fs::remove(pending);
    save(pending,pending_job("un-status")); setenv("FAKE_DPKG_MODE","un",1);
    CHECK(call({"--summary"}).rc==0&&fs::exists(pending)); fs::remove(pending);
    save(pending,pending_job("rc-status")); setenv("FAKE_DPKG_MODE","installed",1); setenv("FAKE_STATUS","rc ",1);
    CHECK(call({"--summary"}).rc==0&&fs::exists(pending)); fs::remove(pending);
    save(pending,pending_job("ri-status",true,"1.2.0")); setenv("FAKE_STATUS","ri ",1);
    CHECK(call({"--summary"}).rc==0&&fs::exists(pending)); fs::remove(pending);
    save(pending,pending_job("unknown-status")); setenv("FAKE_STATUS","xx ",1);
    CHECK(call({"--summary"}).rc==0&&fs::exists(pending)); fs::remove(pending); unsetenv("FAKE_STATUS");
    save(pending,{{"schema_version",2},{"transaction_id","applied"},{"action","install"},{"app_id","a0d1f132-016d-54f3-9a46-9eda6c93fb0a"},{"package","demo-package"},{"previously_installed",false},{"previous_version",""},{"expected_package_version","1.2.0"},{"helper_completed",false},{"app_snapshot",app("a0d1f132-016d-54f3-9a46-9eda6c93fb0a","approved")}});
    setenv("FAKE_DPKG_MODE","installed",1); CHECK(call({"--summary"}).rc==0&&!fs::exists(pending)&&load(installed).contains("a0d1f132-016d-54f3-9a46-9eda6c93fb0a"));
    save(pending,{{"schema_version",2},{"transaction_id","applied-uninstall"},{"action","uninstall"},{"app_id","a0d1f132-016d-54f3-9a46-9eda6c93fb0a"},{"package","demo-package"},{"previously_installed",true},{"previous_version","1.2.0"},{"helper_completed",false},{"app_snapshot",app("a0d1f132-016d-54f3-9a46-9eda6c93fb0a","approved")}});
    setenv("FAKE_DPKG_MODE","absent",1); CHECK(call({"--summary"}).rc==0&&!fs::exists(pending)&&!load(installed).contains("a0d1f132-016d-54f3-9a46-9eda6c93fb0a"));
    save(pending,{{"schema_version",2},{"transaction_id","partial-uninstall"},{"action","uninstall"},{"app_id","a0d1f132-016d-54f3-9a46-9eda6c93fb0a"},{"package","demo-package"},{"previously_installed",true},{"previous_version","1.2.0"},{"helper_completed",false},{"app_snapshot",app("a0d1f132-016d-54f3-9a46-9eda6c93fb0a","approved")}});
    setenv("FAKE_DPKG_MODE","error",1); Result partial_summary=call({"--summary"});
    CHECK(partial_summary.rc==0&&has(partial_summary,"APP\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\tDemo Local\t1.2.0\tUtilities\t1"));
    CHECK(has(partial_summary,"WARN\tInterrupted uninstall pending"));
    Result retry_uninstall=call({"--prepare-package","uninstall","demo"});
    CHECK(retry_uninstall.rc==0&&tx(retry_uninstall)=="partial-uninstall"); fs::remove(pending);
    text(pending,"{broken json\n"); CHECK(call({"--summary"}).rc==0&&!fs::exists(pending));
    setenv("FAKE_DPKG_MODE","installed",1); Result reinstall=call({"--prepare-package","reinstall","demo"});
    CHECK(reinstall.rc==0&&!tx(reinstall).empty()&&has(reinstall,"PACKAGE_JOB\tinstall")&&has(reinstall,"\t1\t"));
    Result reinstall_retry=call({"--prepare-package","reinstall","demo"}); CHECK(tx(reinstall_retry)==tx(reinstall)); fs::remove(pending);
    setenv("FAKE_DPKG_MODE","absent",1);
    CHECK(call({"--prepare-package","uninstall","demo"}).rc!=0);
    CHECK(call({"--prepare-package","reinstall","demo"}).rc!=0);
    CHECK(call({"--prepare-package","upgrade","demo"}).rc!=0);
    setenv("FAKE_DPKG_MODE","installed",1);
    CHECK(call({"--prepare-package","install","demo"}).rc!=0);
    save(pending,{{"schema_version",2},{"transaction_id","badver"},{"action","upgrade"},{"app_id","a0d1f132-016d-54f3-9a46-9eda6c93fb0a"},{"package","demo-package"},{"previously_installed",true},{"previous_version","1.1.0"},{"expected_package_version","1.2.0"},{"helper_completed",true},{"app_snapshot",app("a0d1f132-016d-54f3-9a46-9eda6c93fb0a","approved")}});
    setenv("FAKE_VERSION","1.1.0",1); CHECK(call({"--finalize-package","upgrade","demo","badver"}).rc!=0&&fs::exists(pending));
    CHECK(call({"--summary"}).rc==0&&!load(pending).value("helper_completed",true));
    CHECK(load(pending).value("recovery_reason","")=="package state changed before finalization");
    fs::remove(pending); unsetenv("FAKE_VERSION");
    save(pending,pending_job("files-fail")); complete(pending); setenv("FAKE_FILES_FAIL","1",1);
    CHECK(call({"--finalize-package","install","demo","files-fail"}).rc!=0&&fs::exists(pending)); fs::remove(pending); unsetenv("FAKE_FILES_FAIL");
    setenv("FAKE_DEB_PACKAGE","wrong",1); fs::remove_all(root/"cache/downloads"); CHECK(call({"--prepare-package","install","demo"}).rc!=0&&!fs::exists(pending)); unsetenv("FAKE_DEB_PACKAGE");
    fs::remove_all(root/"cache/downloads"); setenv("FAKE_CURL_SLEEP","3",1);
    setenv("FAKE_DPKG_MODE","absent",1); call_and_kill({"--prepare-package","install","demo"});
    unsetenv("FAKE_CURL_SLEEP"); CHECK(!fs::exists(pending));
    Result after_kill=call({"--prepare-package","install","demo"}); CHECK(after_kill.rc==0&&!tx(after_kill).empty());
    int ready[2]; CHECK(pipe(ready)==0); pid_t holder=fork(); CHECK(holder>=0);
    if (!holder) { close(ready[0]); int lockfd=open((root/"state/package-transaction.lock").c_str(),O_RDWR|O_CREAT,0644); if(lockfd<0||flock(lockfd,LOCK_EX)!=0)_exit(2); write(ready[1],"x",1); sleep(40); _exit(0); }
    close(ready[1]); char marker=0; CHECK(read(ready[0],&marker,1)==1); close(ready[0]);
    setenv("M5APPSTORE_LOCK_TIMEOUT","1",1); Result busy=call({"--prepare-package","install","demo"});
    CHECK(busy.rc!=0&&has(busy,"package transaction is still busy"));
    CHECK(has(busy,"PENDING_BUSY\ta0d1f132-016d-54f3-9a46-9eda6c93fb0a\tinstall\tdemo-package"));
    CHECK(has(busy,"ERROR\tpackage transaction is still busy"));
    // While the background helper owns the lock, opening the Store (--summary)
    // must not wait for the lock: reconciliation is best-effort.
    setenv("M5APPSTORE_LOCK_TIMEOUT","30",1);
    const auto summary_started=std::chrono::steady_clock::now();
    Result held_summary=call({"--summary"});
    CHECK(held_summary.rc==0);
    CHECK(std::chrono::steady_clock::now()-summary_started<std::chrono::seconds(5));
    CHECK(has(held_summary,"PACKAGE_RUNNING\tinstall\tdemo-package"));
    CHECK(has(held_summary,"WARN\tPackage installation still running"));
    const auto status_started=std::chrono::steady_clock::now();
    Result held_status=call({"--package-status"});
    CHECK(held_status.rc==0&&has(held_status,"PACKAGE_RUNNING\tinstall\tdemo-package"));
    CHECK(!has(held_status,"META\t")&&!has(held_status,"APP\t"));
    CHECK(std::chrono::steady_clock::now()-status_started<std::chrono::seconds(2));
    unsetenv("M5APPSTORE_LOCK_TIMEOUT");
    kill(holder,SIGTERM); int holder_status=0; CHECK(waitpid(holder,&holder_status,0)==holder); fs::remove(pending);
    Result idle_status=call({"--package-status"});
    CHECK(idle_status.rc==0&&has(idle_status,"PACKAGE_IDLE")&&!has(idle_status,"PACKAGE_RUNNING"));
    CHECK(call({"--install","demo"}).rc!=0); CHECK(has(call({"--package-helper","install"}),"package helper requires root"));
}
static void sha256_cases() {
    const std::string id="a0d1f132-016d-54f3-9a46-9eda6c93fb0a";
    const std::string sha256=getenv("FAKE_SHA256");
    const std::string md5=getenv("FAKE_MD5");
    const fs::path pending=root/"state/pending-package.json";
    const json base=load(root/"registry.json");
    const json base_download=base["apps"][0]["download"];
    auto use_download=[&](const json &download) {
        json registry=base; registry["apps"][0]["download"]=download;
        save(root/"registry.json",registry);
        CHECK(call({"--sync"}).rc==0);
    };
    auto reset_state=[&]() {
        fs::remove(pending);
        fs::remove_all(root/"cache/downloads");
        unsetenv("FAKE_CURL_FAIL"); unsetenv("FAKE_VERSION");
        setenv("FAKE_DPKG_MODE","absent",1);
    };
    reset_state();
    json download=base_download; download.erase("md5"); download["sha256"]=sha256;
    use_download(download);
    CHECK(call({"--plan","demo"}).rc==0);
    Result prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&!tx(prep).empty()&&fs::exists(pending));
    json saved=load(pending);
    CHECK(saved.value("expected_sha256","")==sha256&&!saved.contains("expected_md5"));
    fs::remove(pending);
    setenv("FAKE_CURL_FAIL","1",1);
    Result cached=call({"--prepare-package","install","demo"});
    CHECK(cached.rc==0&&fs::exists(pending));
    unsetenv("FAKE_CURL_FAIL"); fs::remove(pending);

    reset_state();
    download=base_download; download["md5"]=std::string(32,'0'); download["sha256"]=sha256;
    use_download(download);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    saved=load(pending);
    CHECK(saved.value("expected_sha256","")==sha256&&saved.value("expected_md5","")==std::string(32,'0'));
    fs::remove(pending);

    reset_state();
    download=base_download; download["md5"]=md5; download["sha256"]=std::string(64,'0');
    use_download(download);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"SHA-256 mismatch"));

    reset_state();
    download=base_download; download["md5"]=md5; download["sha256"]="not-a-sha256";
    use_download(download);
    Result invalid_plan=call({"--plan","demo"});
    CHECK(invalid_plan.rc!=0&&has(invalid_plan,"\tchecksum-invalid"));
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"checksum is invalid"));

    reset_state();
    download=base_download; download["md5"]=md5; download["sha256"]="";
    use_download(download);
    invalid_plan=call({"--plan","demo"});
    CHECK(invalid_plan.rc!=0&&has(invalid_plan,"\tchecksum-invalid"));
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"checksum is invalid"));

    reset_state();
    download=base_download; download["md5"]=md5; download["sha256"]=nullptr;
    use_download(download);
    invalid_plan=call({"--plan","demo"});
    CHECK(invalid_plan.rc!=0&&has(invalid_plan,"\tchecksum-invalid"));
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"checksum is invalid"));

    reset_state();
    std::string upper_sha256=sha256;
    for (char &ch : upper_sha256)
        if (ch>='a'&&ch<='z') ch=static_cast<char>(ch-'a'+'A');
    download=base_download; download["md5"]=md5; download["sha256"]=upper_sha256;
    use_download(download);
    CHECK(call({"--plan","demo"}).rc==0);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    saved=load(pending);
    CHECK(saved.value("expected_sha256","")==sha256&&saved.value("expected_md5","")==md5);
    fs::remove(pending);

    reset_state();
    download=base_download; download.erase("md5"); download.erase("sha256");
    use_download(download);
    Result plan=call({"--plan","demo"});
    CHECK(plan.rc!=0&&has(plan,"\tchecksum"));
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"checksum is missing"));

    reset_state();
    use_download(download);
    fs::create_directories(root/"cache/downloads");
    json no_checksum_pending=pending_job("recover-no-checksum");
    no_checksum_pending["deb_path"]=(root/"cache/downloads/missing-demo.deb").string();
    save(pending,no_checksum_pending);
    Result unrecoverable=call({"--prepare-package","install","demo"});
    CHECK(unrecoverable.rc!=0&&has(unrecoverable,"pending package download cannot be recovered from registry metadata"));
    CHECK(fs::exists(pending));
    fs::remove(pending);

    reset_state();
    download=base_download; download.erase("md5"); download["sha256"]=sha256;
    use_download(download);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    fs::path cached_deb;
    for (const auto &entry : fs::directory_iterator(root/"cache/downloads"))
        if (entry.path().filename().string().find("-demo.deb")!=std::string::npos) cached_deb=entry.path();
    CHECK(!cached_deb.empty());
    fs::remove(pending);
    text(cached_deb,"tampered cached deb\n");
    setenv("FAKE_CURL_FAIL","1",1);
    Result cached_mismatch=call({"--prepare-package","install","demo"});
    CHECK(cached_mismatch.rc!=0&&!fs::exists(pending));
    unsetenv("FAKE_CURL_FAIL"); fs::remove(pending);

    reset_state();
    download=base_download; download["md5"]=md5; download["sha256"]=sha256;
    use_download(download);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    json preserved_download=download;
    preserved_download["sha256"]="";
    use_download(preserved_download);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    saved=load(pending);
    CHECK(saved.value("expected_sha256","")==sha256&&saved.value("expected_md5","")==md5);
    fs::remove(pending);

    reset_state();
    download=base_download; download.erase("md5"); download["sha256"]=sha256;
    use_download(download);
    fs::create_directories(root/"cache/downloads");
    fs::copy_file(root/"demo.deb",root/"cache/downloads/cached-demo.deb",fs::copy_options::overwrite_existing);
    text(root/"cache/downloads/cached-demo.deb","tampered saved deb\n");
    json bad_saved_pending=pending_job("recover-bad-cache");
    save(pending,bad_saved_pending);
    Result recovered_bad=call({"--prepare-package","install","demo"});
    CHECK(recovered_bad.rc==0&&tx(recovered_bad)=="recover-bad-cache");
    saved=load(pending);
    CHECK(saved.value("deb_path","")!=bad_saved_pending.value("deb_path",""));
    CHECK(fs::is_regular_file(saved.value("deb_path","")));
    fs::remove(pending);

    reset_state();
    download=base_download; download.erase("sha256"); download["md5"]="not-an-md5";
    use_download(download);
    invalid_plan=call({"--plan","demo"});
    CHECK(invalid_plan.rc!=0&&has(invalid_plan,"\tchecksum-invalid"));
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"checksum is invalid"));

    reset_state();
    download=base_download; download.erase("sha256"); download["md5"]="";
    use_download(download);
    invalid_plan=call({"--plan","demo"});
    CHECK(invalid_plan.rc!=0&&has(invalid_plan,"\tchecksum-invalid"));
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"checksum is invalid"));

    reset_state();
    download=base_download; download.erase("sha256"); download["md5"]=nullptr;
    use_download(download);
    invalid_plan=call({"--plan","demo"});
    CHECK(invalid_plan.rc!=0&&has(invalid_plan,"\tchecksum-invalid"));
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc!=0&&!fs::exists(pending)&&has(prep,"checksum is invalid"));

    reset_state();
    std::string upper_md5=md5;
    for (char &ch : upper_md5)
        if (ch>='a'&&ch<='z') ch=static_cast<char>(ch-'a'+'A');
    download=base_download; download.erase("sha256"); download["md5"]=upper_md5;
    use_download(download);
    CHECK(call({"--plan","demo"}).rc==0);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    saved=load(pending);
    CHECK(saved.value("expected_md5","")==md5&&!saved.contains("expected_sha256"));
    fs::remove(pending);

    reset_state();
    download=base_download; download.erase("sha256"); download.erase("md5"); download["md5sum"]=md5;
    use_download(download);
    CHECK(call({"--plan","demo"}).rc==0);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    saved=load(pending);
    CHECK(saved.value("expected_md5","")==md5&&!saved.contains("expected_sha256"));
    fs::remove(pending);

    reset_state();
    use_download(base_download);
    CHECK(call({"--plan","demo"}).rc==0);
    prep=call({"--prepare-package","install","demo"});
    CHECK(prep.rc==0&&fs::exists(pending));
    saved=load(pending);
    CHECK(saved.value("expected_md5","")==md5&&!saved.contains("expected_sha256"));
    fs::remove(pending);

    reset_state();
    download=base_download; download.erase("md5"); download["sha256"]=sha256;
    use_download(download);
    fs::create_directories(root/"cache/downloads");
    json recovering=pending_job("recover-sha256");
    recovering["deb_path"]=(root/"cache/downloads/missing-demo.deb").string();
    save(pending,recovering);
    Result recovered=call({"--prepare-package","install","demo"});
    CHECK(recovered.rc==0&&tx(recovered)=="recover-sha256");
    saved=load(pending);
    CHECK(saved.value("expected_sha256","")==sha256);
    CHECK(fs::is_regular_file(saved.value("deb_path","")));
    fs::remove(pending);

    reset_state();
    download=base_download; download["md5"]=md5; download["sha256"]=std::string(64,'0');
    use_download(download);
    fs::create_directories(root/"cache/downloads");
    recovering=pending_job("recover-mismatch");
    recovering["deb_path"]=(root/"cache/downloads/missing-demo.deb").string();
    save(pending,recovering);
    Result mismatch=call({"--prepare-package","install","demo"});
    CHECK(mismatch.rc!=0&&has(mismatch,"recovered package SHA-256 mismatch"));
    CHECK(fs::exists(pending));
    fs::remove(pending);

    reset_state();
    download=base_download; download["md5"]=md5; download["sha256"]=sha256;
    use_download(download);
    fs::create_directories(root/"cache/downloads");
    fs::copy_file(root/"demo.deb",root/"cache/downloads/cached-demo.deb",fs::copy_options::overwrite_existing);
    json legacy=pending_job("legacy-md5");
    legacy["expected_md5"]=md5;
    save(pending,legacy);
    Result upgraded=call({"--prepare-package","install","demo"});
    CHECK(upgraded.rc==0&&tx(upgraded)=="legacy-md5");
    saved=load(pending);
    CHECK(saved.value("expected_sha256","")==sha256&&saved.value("expected_md5","")==md5);
    fs::remove(pending);

    reset_state();
    use_download(base_download);
}
int main(int argc,char **argv) {
    CHECK(argc==2); binary=fs::absolute(argv[1]); char t[]="/tmp/appstore-cpp-parity.XXXXXX"; char *p=mkdtemp(t);CHECK(p);root=p;
    fixture();registry_cases();source_selection_cases();region_detection_cases();
#ifdef APPSTORE_NATIVE_IN_PROCESS_TEST
    concurrent_sync_cases();
    optional_metadata_cases();
    cancellation_cases();
#endif
    plan_cases();package_stream_cases();package_cases();sha256_cases();fs::remove_all(root);std::cout<<"native C++ parity tests passed: "<<checks<<" checks\n";
}
