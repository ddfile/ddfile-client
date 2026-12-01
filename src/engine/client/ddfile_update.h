#ifndef ENGINE_CLIENT_DDFILE_UPDATE_H
#define ENGINE_CLIENT_DDFILE_UPDATE_H

#include <base/detect.h>
#include <base/hash.h>

#if defined(CONF_FAMILY_WINDOWS)

#include <filesystem>
#include <future>
#include <memory>
#include <string>

class IHttp;
class IHttpRequest;
class IStorage;

class CDDFileUpdate
{
public:
	enum class EState
	{
		IDLE,
		CHECKING,
		CURRENT,
		AVAILABLE,
		DOWNLOADING,
		STAGING,
		READY,
		UNAVAILABLE,
		FAILED,
	};

	void Tick(IHttp &Http);
	void Start(IHttp &Http, IStorage &Storage);
	void Retry(IHttp &Http);
	bool PrepareRestart() const;
	EState State() const { return m_State; }
	const std::string &Version() const { return m_Version; }
	const char *BuildInfo() const;
	int Progress() const;

	static bool LaunchInstalled(int NumArgs, const char **ppArgs);
	static void ConfirmRunning();
	static bool LaunchPending();

private:
	bool ReadManifest(const unsigned char *pData, size_t Size);
	void Stage(std::filesystem::path Package, bool RemovePackage);

	EState m_State = EState::IDLE;
	std::shared_ptr<IHttpRequest> m_pRequest;
	std::string m_Version;
	char m_aBuildInfo[256]{};
	SHA256_DIGEST m_Sha256{};
	std::filesystem::path m_ArchivePath;
	std::filesystem::path m_Ready;
	std::future<std::filesystem::path> m_Stage;
	bool m_FromInbox = false;
};

#endif

#endif
