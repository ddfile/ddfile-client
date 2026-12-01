#ifndef ENGINE_CLIENT_DDFILE_UPDATE_H
#define ENGINE_CLIENT_DDFILE_UPDATE_H

#include <base/detect.h>
#include <base/hash.h>

#if defined(CONF_FAMILY_WINDOWS)

#include <chrono>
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
		SIGN_IN_REQUIRED,
		PAIRING,
		UNAVAILABLE,
		FAILED,
	};

	void Tick(IHttp &Http);
	void Start(IHttp &Http, IStorage &Storage);
	void Retry(IHttp &Http);
	std::string BeginPairing();
	void CancelPairing();
	bool PrepareRestart() const;
	EState State() const { return m_State; }
	const std::string &Version() const { return m_Version; }
	const char *BuildInfo() const;
	const char *PairingCode() const { return m_aPairingCode; }
	int Progress() const;

	static bool LaunchInstalled(int NumArgs, const char **ppArgs);
	static void ConfirmRunning();
	static bool LaunchPending();

private:
	bool ReadManifest(const unsigned char *pData, size_t Size);
	void Stage(std::filesystem::path Package, bool RemovePackage);
	void CheckFeed(IHttp &Http);
	void RequireSignIn();

	EState m_State = EState::IDLE;
	std::shared_ptr<IHttpRequest> m_pRequest;
	std::string m_Version;
	char m_aBuildInfo[256]{};
	SHA256_DIGEST m_Sha256{};
	std::filesystem::path m_ArchivePath;
	std::filesystem::path m_Ready;
	std::future<std::filesystem::path> m_Stage;
	bool m_FromInbox = false;
	bool m_HasLocalManifest = false;
	bool m_ProofLoaded = false;
	std::string m_Proof;
	char m_aPairingCode[9]{};
	std::chrono::steady_clock::time_point m_PairingDeadline;
	std::chrono::steady_clock::time_point m_NextPoll;
};

#endif

#endif
