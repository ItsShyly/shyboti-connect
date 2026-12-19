// >>> download, check, swap files, start obs again
#include "agent.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <plugin-support.h>

#include <ixwebsocket/IXHttpClient.h>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDesktopServices>
#include <QDir>
#include <QMainWindow>
#include <QMessageBox>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QUrl>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace shy {

static std::atomic<UpdateState> step{UpdateState::Idle};
static std::atomic<bool> cancelled{false};
static std::thread loader;
static const size_t MAX_UPDATE_BYTES = 100 * 1024 * 1024;

std::string updatePlatform()
{
#if defined(_WIN32)
	return "windows";
#elif defined(__APPLE__)
	return "mac";
#else
	return "linux";
#endif
}

UpdateState updateState()
{
	return step;
}

static QString T(const char *key)
{
	return QString::fromUtf8(obs_module_text(key));
}

static QMainWindow *mainWindow()
{
	return static_cast<QMainWindow *>(obs_frontend_get_main_window());
}

// >>> obs asks before closing while one of these runs
static bool outputsRunning()
{
	return obs_frontend_streaming_active() || obs_frontend_recording_active() ||
	       obs_frontend_replay_buffer_active() || obs_frontend_virtualcam_active();
}

static bool blockedByOutputs()
{
	if (!outputsRunning())
		return false;
	QMessageBox::information(mainWindow(), T("Update.Title"), T("Update.Busy"));
	return true;
}

static void openDownload()
{
	QDesktopServices::openUrl(QUrl(QString::fromStdString(relayHttpUrl("/download/" + updatePlatform()))));
}

static void failed(const QString &why)
{
	step = UpdateState::Idle;
	log("Update failed: " + why.toStdString());
	if (QMessageBox::question(mainWindow(), T("Update.Title"), T("Update.Failed").arg(why)) == QMessageBox::Yes)
		openDownload();
}

// vvv download vvv
static std::string httpGet(const std::string &url, int seconds)
{
	if (url.rfind("https://", 0) != 0 && url.rfind("http://localhost", 0) != 0 &&
	    url.rfind("http://127.0.0.1", 0) != 0)
		throw std::runtime_error("bad url");
	ix::HttpClient client;
	auto args = client.createRequest(url);
	args->connectTimeout = 10;
	args->transferTimeout = seconds;
	args->followRedirects = true;
	args->maxRedirects = 5;
	args->onProgressCallback = [](int, int) {
		return !cancelled.load();
	};
	auto res = client.get(url, args);
	if (!res || res->statusCode != 200)
		throw std::runtime_error("download failed (" + std::to_string(res ? res->statusCode : 0) + ")");
	if (res->body.size() > MAX_UPDATE_BYTES)
		throw std::runtime_error("file too big");
	return std::move(res->body);
}

// >>> saved only when size and checksum fit
static fs::path fetchPackage(const fs::path &dir)
{
	json info = json::parse(httpGet(relayHttpUrl("/update/" + updatePlatform()), 20), nullptr, false);
	std::string url = jstr(info, "url");
	std::string sha = jstr(info, "sha256");
	if (url.empty() || sha.size() != 64)
		throw std::runtime_error("no update found");
	std::string body = httpGet(url, 180);
	QByteArray hash = QCryptographicHash::hash(QByteArrayView(body.data(), (qsizetype)body.size()),
						   QCryptographicHash::Sha256);
	if (hash.toHex().toStdString() != sha)
		throw std::runtime_error("checksum does not match");
#ifdef _WIN32
	fs::path file = dir / "plugin.zip";
#else
	fs::path file = dir / "plugin.deb";
#endif
	std::ofstream f(file, std::ios::binary | std::ios::trunc);
	f.write(body.data(), (std::streamsize)body.size());
	f.close();
	if (!f)
		throw std::runtime_error("could not save the file");
	return file;
}

// vvv start obs again vvv
#ifdef _WIN32
static QString psQuote(QString s)
{
	return QLatin1Char('\'') + s.replace(QLatin1Char('\''), QLatin1String("''")) + QLatin1Char('\'');
}
#endif

// >>> helper waits until this obs is gone
static bool startHelper()
{
	QString exe = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
	QStringList args = QCoreApplication::arguments().mid(1);
	QString pid = QString::number(QCoreApplication::applicationPid());
	QProcess p;
	p.setWorkingDirectory(QDir::currentPath());
#ifdef _WIN32
	QString start = QStringLiteral("Start-Process -FilePath %1 -WorkingDirectory %2")
				.arg(psQuote(exe), psQuote(QDir::toNativeSeparators(QDir::currentPath())));
	if (!args.isEmpty()) {
		for (QString &a : args)
			if (a.contains(QLatin1Char(' ')))
				a = QLatin1Char('"') + a + QLatin1Char('"');
		start += QStringLiteral(" -ArgumentList ") + psQuote(args.join(QLatin1Char(' ')));
	}
	QString script = QStringLiteral("Wait-Process -Id %1 -Timeout 120 -ErrorAction SilentlyContinue; "
					"if (-not (Get-Process -Id %1 -ErrorAction SilentlyContinue)) { %2 }")
				 .arg(pid, start);
	p.setProgram(qEnvironmentVariable("SystemRoot", QStringLiteral("C:\\Windows")) +
		     QStringLiteral("\\System32\\WindowsPowerShell\\v1.0\\powershell.exe"));
	p.setArguments(
		{QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"), QStringLiteral("-Command"), script});
	p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
#else
	p.setProgram(QStringLiteral("/bin/sh"));
	p.setArguments({QStringLiteral("-c"),
			QStringLiteral("pid=$1; shift; i=0; while kill -0 \"$pid\" 2>/dev/null; do "
				       "i=$((i+1)); [ $i -gt 240 ] && exit; sleep 0.5; done; exec \"$@\""),
			QStringLiteral("sh"), pid, exe});
	p.setArguments(p.arguments() + args);
#endif
	return p.startDetached();
}

static void restartObs()
{
	if (blockedByOutputs())
		return;
	QMainWindow *main = mainWindow();
	if (!main || !startHelper()) {
		QMessageBox::information(main, T("Update.Title"), T("Update.Reopen"));
		return;
	}
	main->close();
}

// vvv install vvv
#ifdef _WIN32
static fs::path modulePath(const char *p)
{
	return fs::absolute(fs::u8path(p ? p : ""));
}

static fs::path oldName(const fs::path &p)
{
	fs::path o = p;
	o += ".old";
	return o;
}

// >>> windows can rename a loaded dll, only not overwrite it
static void swapFiles(const std::vector<std::pair<fs::path, fs::path>> &files)
{
	std::vector<std::pair<fs::path, bool>> done;
	try {
		for (auto &[from, to] : files) {
			fs::create_directories(to.parent_path());
			bool had = fs::exists(to);
			if (had) {
				std::error_code ec;
				fs::remove(oldName(to), ec);
				fs::rename(to, oldName(to));
			}
			done.push_back({to, had});
			fs::copy_file(from, to);
		}
	} catch (...) {
		for (auto it = done.rbegin(); it != done.rend(); ++it) {
			std::error_code ec;
			fs::remove(it->first, ec);
			if (it->second)
				fs::rename(oldName(it->first), it->first, ec);
		}
		throw;
	}
}

static void addTree(std::vector<std::pair<fs::path, fs::path>> &files, const fs::path &from, const fs::path &to)
{
	if (!fs::exists(from))
		return;
	for (auto &e : fs::recursive_directory_iterator(from))
		if (e.is_regular_file())
			files.push_back({e.path(), to / fs::relative(e.path(), from)});
}

static void unpack(const fs::path &file, const fs::path &dir)
{
	QProcess p;
	p.setProgram(qEnvironmentVariable("SystemRoot", QStringLiteral("C:\\Windows")) +
		     QStringLiteral("\\System32\\tar.exe"));
	p.setArguments({QStringLiteral("-xf"), QString::fromStdWString(file.wstring()), QStringLiteral("-C"),
			QString::fromStdWString(dir.wstring())});
	p.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
	p.start();
	if (!p.waitForFinished(60000) || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0)
		throw std::runtime_error("could not unpack the download");
	if (!fs::exists(dir / PLUGIN_NAME / "bin" / "64bit" / (std::string(PLUGIN_NAME) + ".dll")))
		throw std::runtime_error("the download has no plugin inside");
}

static void install(const std::shared_ptr<QTemporaryDir> &tmp, const fs::path &)
{
	fs::path src = fs::path(tmp->path().toStdWString()) / PLUGIN_NAME;
	std::vector<std::pair<fs::path, fs::path>> files;
	try {
		addTree(files, src / "bin" / "64bit",
			modulePath(obs_get_module_binary_path(obs_current_module())).parent_path());
		addTree(files, src / "data", modulePath(obs_get_module_data_path(obs_current_module())));
		swapFiles(files);
	} catch (const fs::filesystem_error &e) {
		bool rights = e.code() == std::errc::permission_denied;
		failed(rights ? T("Update.NoRights") : QString::fromLocal8Bit(e.what()));
		return;
	}
	step = UpdateState::Installed;
	log("Update installed, OBS restarts.");
	restartObs();
}

void updateCleanup()
{
	std::error_code ec;
	bool any = fs::remove(oldName(modulePath(obs_get_module_binary_path(obs_current_module()))), ec);
	fs::path data = modulePath(obs_get_module_data_path(obs_current_module()));
	std::vector<fs::path> old;
	for (fs::recursive_directory_iterator it(data, ec), end; !ec && it != end; it.increment(ec))
		if (it->path().extension() == ".old")
			old.push_back(it->path());
	for (auto &p : old)
		fs::remove(p, ec);
	if (any)
		log(std::string("Updated to v") + PLUGIN_VERSION + ".");
}
#else
// >>> system package, the desktop asks for the password
static bool canInstall()
{
#ifdef __APPLE__
	return false;
#else
	std::string bin = obs_get_module_binary_path(obs_current_module());
	return bin.rfind("/usr/", 0) == 0 && !fs::exists("/.flatpak-info") &&
	       !QStandardPaths::findExecutable(QStringLiteral("pkexec")).isEmpty() &&
	       !QStandardPaths::findExecutable(QStringLiteral("apt-get")).isEmpty();
#endif
}

static void unpack(const fs::path &, const fs::path &) {}

static void install(const std::shared_ptr<QTemporaryDir> &tmp, const fs::path &file)
{
	auto *p = new QProcess(mainWindow());
	QObject::connect(p, &QProcess::errorOccurred, p, [p](QProcess::ProcessError e) {
		if (e != QProcess::FailedToStart)
			return;
		p->deleteLater();
		failed(p->errorString());
	});
	QObject::connect(p, &QProcess::finished, p, [p, tmp](int code, QProcess::ExitStatus st) {
		p->deleteLater();
		// >>> 126 = password window closed
		if (st == QProcess::NormalExit && code == 126) {
			step = UpdateState::Idle;
			return;
		}
		if (st != QProcess::NormalExit || code != 0) {
			failed(QStringLiteral("apt %1").arg(code));
			return;
		}
		step = UpdateState::Installed;
		log("Update installed, OBS restarts.");
		restartObs();
	});
	p->start(QStringLiteral("pkexec"), {QStringLiteral("apt-get"), QStringLiteral("install"), QStringLiteral("-y"),
					    QString::fromStdString(file.string())});
}

void updateCleanup() {}
#endif

// vvv button vvv
static void joinLoader()
{
	if (loader.joinable())
		loader.join();
}

void updateRun()
{
	if (step == UpdateState::Loading)
		return;
	if (step == UpdateState::Installed) {
		restartObs();
		return;
	}
#ifndef _WIN32
	if (!canInstall()) {
		openDownload();
		return;
	}
#endif
	if (blockedByOutputs())
		return;
	if (QMessageBox::question(mainWindow(), T("Update.Title"), T("Update.Confirm")) != QMessageBox::Yes)
		return;
	joinLoader();
	step = UpdateState::Loading;
	cancelled = false;
	loader = std::thread([] {
		auto tmp = std::make_shared<QTemporaryDir>();
		QString error;
		fs::path file;
		try {
			if (!tmp->isValid())
				throw std::runtime_error("no temp folder");
#ifdef _WIN32
			fs::path dir(tmp->path().toStdWString());
#else
			fs::path dir(tmp->path().toStdString());
#endif
			file = fetchPackage(dir);
			unpack(file, dir);
		} catch (const std::exception &e) {
			error = QString::fromLocal8Bit(e.what());
		}
		if (cancelled)
			return;
		runOnUi([tmp, file, error] {
			if (cancelled)
				return;
			if (!error.isEmpty()) {
				failed(error);
				return;
			}
			// >>> stream may have started while loading
			if (blockedByOutputs()) {
				step = UpdateState::Idle;
				return;
			}
			install(tmp, file);
		});
	});
}

void updateStop()
{
	cancelled = true;
	joinLoader();
}

} // namespace shy
