#pragma once
// >>> one shared header on purpose
#include <nlohmann/json.hpp>
#include <functional>
#include <string>
#include <vector>

using json = nlohmann::json;

namespace shy {

// vvv settings and log vvv
struct Config {
	std::string token;
	std::string relayUrl = "wss://shyboti.de/api/agent";
	bool autoConnect = true;
	bool dockShown = false;
	int previewQuality = 2; // <<< 0 off, 1 low, 2 medium, 3 high
	bool previewAutoLower = true;
	bool warmScenes = true;
};
Config loadConfig();
void saveConfig(const Config &c);
std::string configPath(const std::string &file);
void log(const std::string &msg);
std::vector<std::string> recentLog();
json readJsonFile(const std::string &path);
bool writeJsonFile(const std::string &path, const json &j);

// vvv safe json reads vvv
std::string jstr(const json &j, const char *key, const std::string &def = "");
bool jnum(const json &j, const char *key, double &out);
bool jtruthy(const json &j, const char *key);
std::string dumpJson(const json &j);

// vvv obs side vvv
bool obsApiReady();
json obsRequest(const std::string &type, const json &data = json());
json handleRelayRequest(const std::string &type, const json &data);
void obsEventsStart();
void obsEventsStop();
void obsEventsTick();
void warmSweep(bool all);
void warmConfigure(bool on);

// vvv relay vvv
enum class RelayState { Off, Connecting, Connected, InvalidToken, Replaced };
void agentStart();
void agentStop();
void relayStart();
void relayStop();
RelayState relayState();
std::string relayChannel();
std::string relayLatestPlugin();
std::string relayHttpUrl(const std::string &path);
void relaySendEvent(const std::string &type, const json &data);
bool relaySendBinary(const std::string &buf);

// vvv live preview vvv
void previewRegister();
json previewSet(const std::vector<std::string> &wanted);
void previewOff();
void previewTick();
void previewConfigure(int quality, bool autoLower);
void previewNoteCongestion(bool congested);

// vvv rules vvv
void rulesLoad();
void rulesSet(const json &rules);
void rulesOnBitrate(int kbps);
size_t rulesCount();

// vvv updater vvv
enum class UpdateState { Idle, Loading, Installed };
UpdateState updateState();
std::string updatePlatform();
void updateRun();
void updateStop();
void updateCleanup();

// vvv ui vvv
void uiInit();
void uiLoaded();
void uiShutdown();
void runOnUi(std::function<void()> fn);
json probeProjector();

} // namespace shy
