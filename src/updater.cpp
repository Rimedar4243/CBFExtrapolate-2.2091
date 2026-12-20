// Update notice and one-click install for this fork.
//
// Geode only looks for updates on its own index, where this mod id belongs to
// the original. This asks the fork's GitHub releases instead, once per game
// start, from the main menu. Nothing here runs in a level or touches gameplay:
// results that arrive while a level is open wait for the next main menu.
#include <Geode/Geode.hpp>
#include <Geode/modify/MenuLayer.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/utils/crypto.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/general.hpp>
#include <Geode/utils/web.hpp>
#include <asp/fs/fs.hpp>

using namespace geode::prelude;

namespace {
constexpr auto kLatestRelease =
    "https://api.github.com/repos/Rimedar4243/CBFExtrapolate-2.2091/releases/"
    "latest";
constexpr auto kReleasePage =
    "https://github.com/Rimedar4243/CBFExtrapolate-2.2091/releases/latest";
// The repository may be renamed again, its owner may not change.
constexpr std::string_view kDownloadPrefix = "https://github.com/Rimedar4243/";
constexpr auto kUserAgent = "CBFExtrapolate-updater";

struct Release {
  VersionInfo version;
  std::string url;
  std::string sha256;
};

bool g_checked = false;
geode::Function<void(MenuLayer *)> g_pending;

// Runs the task now if the main menu is open, otherwise when it opens next.
void runInMenu(geode::Function<void(MenuLayer *)> task) {
  auto scene = CCDirector::get()->getRunningScene();
  auto menu = scene ? scene->getChildByType<MenuLayer>(0) : nullptr;
  if (menu) {
    task(menu);
  } else {
    g_pending = std::move(task);
  }
}

void showPopup(MenuLayer *menu, char const *title, std::string text,
               char const *btn1, char const *btn2,
               geode::Function<void()> onSecond) {
  auto popup = geode::createQuickPopup(
      title, std::move(text), btn1, btn2,
      [onSecond = std::move(onSecond)](FLAlertLayer *, bool second) mutable {
        if (second && onSecond)
          onSecond();
      },
      false, true);
  popup->m_scene = menu;
  popup->show();
}

Result<Release> parseRelease(matjson::Value const &json) {
  auto tag = json["tag_name"].asString().unwrapOr(std::string());
  GEODE_UNWRAP_INTO(auto version, VersionInfo::parse(tag));

  auto const fileName = fmt::format("{}.geode", Mod::get()->getID());
  auto const &assets = json["assets"];
  if (!assets.isArray())
    return Err("The release has no files");
  for (auto const &asset : assets) {
    if (asset["name"].asString().unwrapOr(std::string()) != fileName)
      continue;

    auto url = asset["browser_download_url"].asString().unwrapOr(std::string());
    auto digest = asset["digest"].asString().unwrapOr(std::string());
    constexpr std::string_view kSha = "sha256:";
    if (!url.starts_with(kDownloadPrefix))
      return Err("Unexpected download address");
    if (!digest.starts_with(kSha))
      return Err("The release has no checksum");
    return Ok(Release{version, url, digest.substr(kSha.size())});
  }
  return Err("The release has no " + fileName);
}

// Everything is verified on a copy; the installed package is only replaced by
// a file that is intact, is this mod, and can be loaded by this game.
Result<> install(web::WebResponse const &response, Release const &release) {
  if (!response.ok())
    return Err(fmt::format("Download failed ({})", response.code()));

  auto const &data = response.data();
  if (geode::sha256(data).toString() != release.sha256)
    return Err("The downloaded file is damaged");

  auto copy = Mod::get()->getSaveDir() / "update.geode";
  if (auto res = file::writeBinary(copy, data); !res) {
    std::string error = std::move(res).unwrapErr();
    return Err(std::move(error));
  }
  auto check = [&]() -> Result<> {
    auto meta = ModMetadata::createFromGeodeFile(copy);
    if (meta.hasErrors())
      return Err("The downloaded package is not valid");
    if (meta.getID().view() != Mod::get()->getID().view())
      return Err("The downloaded package is a different mod");
    if (meta.getVersion() != release.version)
      return Err("The downloaded package has a different version");
    GEODE_UNWRAP(meta.checkTargetVersions());
    GEODE_UNWRAP_INTO(auto zip, file::Unzip::create(ByteSpan(data)));
    if (!zip.hasEntry(meta.getBinaryName().view()))
      return Err("The update does not support this platform");
    return Ok();
  }();
  (void)asp::fs::remove(copy);
  if (!check)
    return check;

  if (auto res = file::writeBinarySafe(Mod::get()->getPackagePath(), data);
      !res) {
    std::string error = std::move(res).unwrapErr();
    return Err(std::move(error));
  }
  return Ok();
}

// "v2.5.2 -> v2.5.4": the version running in this game, then the new one. The
// arrow is plain ASCII because the game's fonts may not have a real one.
std::string versionChange(Release const &release) {
  return fmt::format("<cy>{}</c> -> <cg>{}</c>",
                     Mod::get()->getVersion().toVString(),
                     release.version.toVString());
}

void onDownloaded(MenuLayer *menu, web::WebResponse const &response,
                  Release const &release) {
  if (auto res = install(response, release); !res) {
    log::error("Update failed: {}", res.unwrapErr());
    showPopup(menu, "Update failed",
              fmt::format("{}.\nYou can also download it by hand.",
                          res.unwrapErr()),
              "OK", "Open page",
              [] { web::openLinkInBrowser(kReleasePage); });
    return;
  }
  log::info("Installed update {}", release.version.toVString());
  showPopup(menu, "Updated",
            fmt::format("CBF Extrapolate\n{}\nThe new version starts after a "
                        "restart.",
                        versionChange(release)),
            "Later", "Restart", [] { utils::game::restart(true); });
}

[[maybe_unused]] void download(Release release) {
  Notification::create("Downloading update...", NotificationIcon::Loading, 2.f)
      ->show();
  auto req = web::WebRequest();
  req.userAgent(kUserAgent).timeout(asp::Duration::fromSecs(120));
  async::spawn(req.get(release.url), [release](web::WebResponse response) {
    runInMenu([release, response = std::move(response)](MenuLayer *menu) {
      onDownloaded(menu, response, release);
    });
  });
}

void offer(MenuLayer *menu, Release const &release) {
  auto text =
      fmt::format("CBF Extrapolate\n{}", versionChange(release));
#ifdef GEODE_IS_IOS
  // Without JIT, iOS only loads binaries that were signed beforehand.
  showPopup(menu, "Update available", text, "Later", "Open page",
            [] { web::openLinkInBrowser(kReleasePage); });
#else
  showPopup(menu, "Update available", text, "Later", "Update",
            [release] { download(release); });
#endif
}

void checkForUpdate() {
  auto req = web::WebRequest();
  req.userAgent(kUserAgent).timeout(asp::Duration::fromSecs(15));
  async::spawn(req.get(kLatestRelease), [](web::WebResponse response) {
    if (!response.ok()) {
      log::warn("Update check failed ({})", response.code());
      return;
    }
    auto json = response.json();
    if (!json) {
      log::warn("Update check returned invalid data");
      return;
    }
    auto release = parseRelease(json.unwrap());
    if (!release) {
      log::warn("Update check: {}", release.unwrapErr());
      return;
    }
    if (release.unwrap().version <= Mod::get()->getVersion())
      return;
    runInMenu([release = release.unwrap()](MenuLayer *menu) {
      offer(menu, release);
    });
  });
}
} // namespace

class $modify(UpdaterMenuLayer, MenuLayer) {
  bool init() {
    if (!MenuLayer::init())
      return false;
    // After the fade-in, so a popup is not opened on a menu still appearing.
    this->runAction(CCSequence::create(
        CCDelayTime::create(1.f),
        CCCallFunc::create(this,
                           callfunc_selector(UpdaterMenuLayer::onMenuReady)),
        nullptr));
    return true;
  }

  void onMenuReady() {
    if (g_pending) {
      auto task = std::move(g_pending);
      g_pending = nullptr;
      task(this);
    }
    if (!g_checked && Mod::get()->getSettingValue<bool>("check-updates")) {
      g_checked = true;
      checkForUpdate();
    }
  }
};
