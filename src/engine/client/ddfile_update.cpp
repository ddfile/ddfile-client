#include "ddfile_update.h"

#if defined(CONF_FAMILY_WINDOWS)

#include <base/hash_ctxt.h>
#include <base/log.h>
#include <base/secure.h>
#include <base/str.h>
#include <base/windows.h>

#include <engine/external/json-parser/json.h>
#include <engine/http.h>
#include <engine/shared/json.h>
#include <engine/storage.h>

#include <game/version.h>

#include <windows.h>
// BCrypt declarations use Windows typedefs.
// clang-format off
#include <bcrypt.h>
#include <wincrypt.h>
// clang-format on

#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <optional>
#include <string_view>
#include <utility>

namespace
{
	namespace fs = std::filesystem;

	constexpr auto UPDATES = L".ddfile-updates";
	constexpr auto EXE = L"DDFile-Client.exe";
	constexpr auto ARCHIVE = L"DDFile-Client-windows.zip";
	constexpr auto CHANNEL = CLIENT_UPDATE_VARIANT "/windows-x64";
#if defined(DDFILE_UPDATE_FEED)
	constexpr auto FEED = DDFILE_UPDATE_FEED "/" CLIENT_UPDATE_VARIANT "/windows-x64/";
	constexpr auto PREVIEW_CREDENTIAL = L"preview-access";
#endif
	constexpr auto MAX_MANIFEST = 8192u;
	constexpr auto MAX_ARCHIVE = 256 * 1024 * 1024;
	constexpr auto BUILD_INFO = "TClient " TCLIENT_VERSION " / DDNet " GAME_RELEASE_VERSION;
	constexpr auto PUBLIC_KEY =
		"e47e4ac74e14a6f80cb0da97706274f0d45922f2b6cab1be732fcf0cb918925524"
		"2f77a1aa9a15b8254a72fff6ffb8aa2e04809fdd5623ea80b34285680cb6cd";

	fs::path gs_Restart;

	std::optional<std::array<int, 3>> ParseVersion(std::string_view Text)
	{
		std::array<int, 3> Parts{};
		for(size_t Index = 0; Index < Parts.size(); ++Index)
		{
			const size_t Dot = Text.find('.');
			if((Dot == Text.npos) != (Index == Parts.size() - 1))
				return std::nullopt;
			const auto Part = Text.substr(0, Dot);
			if(Part.empty() || Part.size() > 6 || (Part.size() > 1 && Part.front() == '0'))
				return std::nullopt;
			const char *pEnd = Part.data() + Part.size();
			const auto Result = std::from_chars(Part.data(), pEnd, Parts[Index]);
			if(Result.ec != std::errc{} || Result.ptr != pEnd || Parts[Index] < 0)
				return std::nullopt;
			if(Dot != Text.npos)
				Text.remove_prefix(Dot + 1);
		}
		return Parts;
	}

	std::optional<std::array<int, 3>> SlotVersion(std::string_view Slot)
	{
		const size_t Dash = Slot.find('-');
		if(Dash == Slot.npos || Slot.size() > 64 || Slot.substr(Dash + 1).empty() ||
			Slot.find_first_not_of("0123456789.-") != Slot.npos)
			return std::nullopt;
		return ParseVersion(Slot.substr(0, Dash));
	}

	fs::path RunningExe()
	{
		std::wstring Path(32768, L'\0');
		const DWORD Length = GetModuleFileNameW(nullptr, Path.data(), Path.size());
		if(!Length || Length >= Path.size())
			return {};
		Path.resize(Length);
		return fs::path(Path);
	}

	fs::path InstallRoot()
	{
		const auto Directory = RunningExe().parent_path();
		return Directory.parent_path().filename() == UPDATES ? Directory.parent_path().parent_path() : Directory;
	}

	std::optional<std::string> ReadSmall(const fs::path &Path, size_t Limit)
	{
		std::ifstream Stream(Path, std::ios::binary);
		if(!Stream)
			return std::nullopt;
		std::string Data(Limit + 1, '\0');
		Stream.read(Data.data(), Data.size());
		if(Stream.bad() || Stream.gcount() > static_cast<std::streamsize>(Limit))
			return std::nullopt;
		Data.resize(Stream.gcount());
		return Data;
	}

	bool IsOrdinary(const fs::path &Path, bool Directory)
	{
		const DWORD Flags = GetFileAttributesW(Path.c_str());
		return Flags != INVALID_FILE_ATTRIBUTES && (Flags & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
		       ((Flags & FILE_ATTRIBUTE_DIRECTORY) != 0) == Directory;
	}

	std::string UniqueSuffix()
	{
		return std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
	}

	// The arguments are already quoted for the native Windows command-line parser.
	HANDLE Spawn(const fs::path &Exe, std::wstring Arguments, DWORD Flags)
	{
		if(!IsOrdinary(Exe, false))
			return nullptr;
		std::wstring Command = L"\"" + Exe.wstring() + L"\" " + Arguments;
		STARTUPINFOW Startup{};
		Startup.cb = sizeof(Startup);
		PROCESS_INFORMATION Process{};
		if(!CreateProcessW(Exe.c_str(), Command.data(), nullptr, nullptr, FALSE, Flags, nullptr, Exe.parent_path().c_str(), &Startup, &Process))
			return nullptr;
		CloseHandle(Process.hThread);
		return Process.hProcess;
	}

	bool StartExe(const fs::path &Exe, std::wstring Arguments = {})
	{
		const HANDLE Process = Spawn(Exe, std::move(Arguments), 0);
		if(!Process)
			return false;
		CloseHandle(Process);
		return true;
	}

bool VerifyManifest(std::string_view Payload, unsigned char *pSignature)
	{
		struct
		{
			BCRYPT_ECCKEY_BLOB m_Header{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32};
			unsigned char m_aCoordinates[64]{};
		} Public{};
		if(str_hex_decode(Public.m_aCoordinates, sizeof(Public.m_aCoordinates), PUBLIC_KEY) != 0)
			return false;

		BCRYPT_ALG_HANDLE Algorithm = nullptr;
		if(BCryptOpenAlgorithmProvider(&Algorithm, BCRYPT_ECDSA_P256_ALGORITHM, nullptr, 0) < 0)
			return false;
		BCRYPT_KEY_HANDLE Key = nullptr;
		const bool Imported = BCryptImportKeyPair(Algorithm, nullptr, BCRYPT_ECCPUBLIC_BLOB, &Key,
					      reinterpret_cast<PUCHAR>(&Public), sizeof(Public), 0) >= 0;
		auto Hash = sha256(Payload.data(), Payload.size());
		const bool Verified = Imported && BCryptVerifySignature(Key, nullptr, Hash.data, sizeof(Hash.data),
									   pSignature, 64, 0) >= 0;
		if(Key)
			BCryptDestroyKey(Key);
		BCryptCloseAlgorithmProvider(Algorithm, 0);
		return Verified;
	}

	bool CheckArchive(const fs::path &Package, const SHA256_DIGEST &Expected)
	{
		std::error_code Error;
		const auto Size = fs::file_size(Package, Error);
		if(Error || Size == 0 || Size > MAX_ARCHIVE)
			return false;
		std::ifstream Stream(Package, std::ios::binary);
		SHA256_CTX Context;
		sha256_init(&Context);
		std::array<char, 65536> Buffer;
		while(Stream.read(Buffer.data(), Buffer.size()) || Stream.gcount() > 0)
			sha256_update(&Context, Buffer.data(), Stream.gcount());
		return Stream.eof() && !Stream.bad() && sha256_finish(&Context) == Expected;
	}

	bool Extract(const fs::path &Archive, const fs::path &Directory)
	{
		wchar_t aSystem[MAX_PATH];
		const UINT Length = GetSystemDirectoryW(aSystem, std::size(aSystem));
		if(!Length || Length >= std::size(aSystem))
			return false;
		const auto Tar = fs::path(aSystem) / L"tar.exe";
		const auto Arguments = L"-xf \"" + Archive.wstring() + L"\" -C \"" + Directory.wstring() +
				       L"\" --strip-components 1 --no-same-owner --no-same-permissions";
		const HANDLE Process = Spawn(Tar, Arguments, CREATE_NO_WINDOW);
		if(!Process)
			return false;
		DWORD Status = 1;
		if(WaitForSingleObject(Process, 30000) == WAIT_OBJECT_0)
			GetExitCodeProcess(Process, &Status);
		else
			TerminateProcess(Process, 1);
		CloseHandle(Process);
		return Status == 0 && IsOrdinary(Directory / EXE, false) &&
		       IsOrdinary(Directory / L"data" / L"ddfile" / L"gui_tee.png", false);
	}

	bool WriteMarker(const fs::path &Path, std::string_view Value)
	{
		std::ofstream Stream(Path, std::ios::binary | std::ios::trunc);
		Stream.write(Value.data(), Value.size());
		Stream.close();
		return bool(Stream);
	}

#if defined(DDFILE_UPDATE_FEED)
	DATA_BLOB Blob(std::string_view Data)
	{
		return {static_cast<DWORD>(Data.size()), reinterpret_cast<BYTE *>(const_cast<char *>(Data.data()))};
	}

	std::string LoadPreviewProof()
	{
		const auto Credential = InstallRoot() / UPDATES / PREVIEW_CREDENTIAL;
		if(!IsOrdinary(Credential, false))
			return {};
		const auto Encrypted = ReadSmall(Credential, 4096);
		if(!Encrypted)
			return {};
		auto Input = Blob(*Encrypted);
		DATA_BLOB Output{};
		if(!CryptUnprotectData(&Input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &Output))
			return {};
		std::string Proof(reinterpret_cast<const char *>(Output.pbData), Output.cbData);
		LocalFree(Output.pbData);
		if(Proof.size() != 64 || Proof.find_first_not_of("0123456789abcdef") != std::string::npos)
			Proof.clear();
		return Proof;
	}

	void StorePreviewProof(std::string_view Proof)
	{
		const auto Root = InstallRoot() / UPDATES;
		std::error_code Error;
		fs::create_directory(Root, Error);
		if(Error || !IsOrdinary(Root, true))
			return;
		auto Input = Blob(Proof);
		DATA_BLOB Output{};
		if(!CryptProtectData(&Input, L"DDFile Client preview updates", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &Output))
			return;
		const auto Temporary = Root / ("preview-" + UniqueSuffix() + ".tmp");
		const bool Written = WriteMarker(Temporary, {reinterpret_cast<const char *>(Output.pbData), Output.cbData});
		LocalFree(Output.pbData);
		if(!Written || !MoveFileExW(Temporary.c_str(), (Root / PREVIEW_CREDENTIAL).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			DeleteFileW(Temporary.c_str());
	}
#endif

	fs::path StageArchive(const fs::path &Package, bool RemovePackage, const std::string &Version, const SHA256_DIGEST &Hash)
	{
		std::error_code Error;
		const auto PackageSize = fs::file_size(Package, Error);
		if(Error || PackageSize == 0 || PackageSize > MAX_ARCHIVE || !IsOrdinary(Package, false))
			return {};
		const auto Root = InstallRoot() / UPDATES;
		fs::create_directory(Root, Error);
		if(Error || !IsOrdinary(Root, true))
			return {};

		const std::string Suffix = UniqueSuffix();
		const auto Staging = Root / ("partial-" + Suffix);
		const auto StageZip = Root / ("archive-" + Suffix + ".zip");
		const std::string Slot = Version + "-" + Suffix;
		const auto Target = Root / Slot;
		const bool Copied = fs::copy_file(Package, StageZip, fs::copy_options::none, Error);
		if(RemovePackage)
			DeleteFileW(Package.c_str());
		const bool Ready = Copied && CheckArchive(StageZip, Hash) && fs::create_directory(Staging, Error) &&
				   Extract(StageZip, Staging) && WriteMarker(Staging / L".pending", Slot) &&
				   MoveFileExW(Staging.c_str(), Target.c_str(), MOVEFILE_WRITE_THROUGH);
		if(IsOrdinary(StageZip, false))
			DeleteFileW(StageZip.c_str());
		if(!Ready)
		{
			// Only remove the fresh directory created by this attempt, without following reparse points.
			const auto CanonicalRoot = fs::canonical(Root, Error);
			if(!Error && IsOrdinary(Staging, true))
			{
				const auto CanonicalStaging = fs::canonical(Staging, Error);
				if(!Error && CanonicalStaging.parent_path() == CanonicalRoot)
					fs::remove_all(CanonicalStaging, Error);
			}
			return {};
		}
		return Target / EXE;
	}
}

bool CDDFileUpdate::ReadManifest(const unsigned char *pData, size_t Size)
{
	if(!pData || !Size || Size > MAX_MANIFEST)
		return false;
	const std::unique_ptr<json_value, decltype(&json_value_free)> pEnvelope(JsonParse(reinterpret_cast<const json_char *>(pData), Size), json_value_free);
	if(!pEnvelope)
		return false;
	const auto &Payload = (*pEnvelope)["manifest"];
	const auto &Signature = (*pEnvelope)["signature"];
	if(Payload.type != json_string || Signature.type != json_string)
		return false;
	std::array<char, MAX_MANIFEST> Buffer{};
	// The base64 decoder reserves space for the padding before decoding.
	std::array<unsigned char, 66> SignatureBytes{};
	const int Length = str_base64_decode(Buffer.data(), Buffer.size(), Payload.u.string.ptr);
	if(Length <= 0 || str_base64_decode(SignatureBytes.data(), SignatureBytes.size(), Signature.u.string.ptr) != 64 ||
		!VerifyManifest(std::string_view(Buffer.data(), Length), SignatureBytes.data()))
		return false;

	const std::unique_ptr<json_value, decltype(&json_value_free)> pManifest(JsonParse(Buffer.data(), Length), json_value_free);
	if(!pManifest)
		return false;
	const auto &Schema = (*pManifest)["schema"];
	const auto &Version = (*pManifest)["version"];
	const auto &Channel = (*pManifest)["channel"];
	const auto &Hash = (*pManifest)["sha256"];
	if(Schema.type != json_integer || Schema.u.integer != 1 || Version.type != json_string || Channel.type != json_string ||
		Hash.type != json_string || Hash.u.string.length != 64 || str_comp(Channel, CHANNEL) != 0 ||
		sha256_from_str(&m_Sha256, Hash) != 0)
		return false;
	const auto Remote = ParseVersion(std::string_view(Version.u.string.ptr, Version.u.string.length));
	if(!Remote)
		return false;
	m_Version.assign(Version.u.string.ptr, Version.u.string.length);
	str_copy(m_aBuildInfo, BUILD_INFO);
	auto RecordNewBase = [&](const char *pName, const char *pInstalled, const json_value &Current) {
		if(Current.type != json_string)
			return;
		const auto Latest = ParseVersion(std::string_view(Current.u.string.ptr, Current.u.string.length));
		const auto Installed = ParseVersion(pInstalled);
		if(Latest && Installed && *Latest > *Installed)
		{
			char aNote[96];
			str_format(aNote, sizeof(aNote), "\n%s %s available upstream", pName, Current.u.string.ptr);
			str_append(m_aBuildInfo, aNote);
		}
	};
	const auto &Upstream = (*pManifest)["upstream"];
	RecordNewBase("TClient", TCLIENT_VERSION, Upstream["tclient"]);
	RecordNewBase("DDNet", GAME_RELEASE_VERSION, Upstream["ddnet"]);
	m_State = *Remote > *ParseVersion(CLIENT_RELEASE_VERSION) ? EState::AVAILABLE : EState::CURRENT;
	return true;
}

void CDDFileUpdate::Retry(IHttp &Http)
{
#if !defined(CONF_ARCH_AMD64)
	m_State = EState::UNAVAILABLE;
	return;
#endif
	const auto Inbox = InstallRoot() / L"updates" / L"update.json";
	m_HasLocalManifest = false;
	m_FromInbox = false;
	if(const auto Manifest = ReadSmall(Inbox, MAX_MANIFEST))
	{
		if(ReadManifest(reinterpret_cast<const unsigned char *>(Manifest->data()), Manifest->size()))
		{
			m_HasLocalManifest = true;
			if(m_State == EState::AVAILABLE)
			{
				m_FromInbox = true;
				return;
			}
		}
		else
		{
			m_State = EState::FAILED;
			return;
		}
	}
#if defined(DDFILE_UPDATE_FEED)
	if(!m_ProofLoaded)
	{
		m_Proof = LoadPreviewProof();
		m_ProofLoaded = true;
	}
	if(m_Proof.empty())
	{
		m_State = EState::SIGN_IN_REQUIRED;
		return;
	}
	m_State = EState::CHECKING;
	CheckFeed(Http);
#else
	(void)Http;
	if(!m_HasLocalManifest)
		m_State = EState::UNAVAILABLE;
#endif
}

void CDDFileUpdate::CheckFeed(IHttp &Http)
{
#if defined(DDFILE_UPDATE_FEED)
	const std::string Url = std::string(FEED) + "manifest.json";
	m_pRequest = HttpGet(Url.c_str());
	m_pRequest->HeaderString("Authorization", ("Bearer " + m_Proof).c_str());
	m_pRequest->Timeout(CTimeout{2500, 6000, 0, 0});
	m_pRequest->MaxResponseSize(MAX_MANIFEST);
	m_pRequest->FailOnErrorStatus(false);
	Http.Run(m_pRequest);
#else
	(void)Http;
#endif
}

std::string CDDFileUpdate::BeginPairing()
{
#if defined(DDFILE_UPDATE_FEED)
	SHA256_DIGEST Random;
	secure_random_fill(Random.data, sizeof(Random.data));
	char aProof[SHA256_MAXSTRSIZE];
	sha256_str(Random, aProof, sizeof(aProof));
	m_Proof = aProof;
	char aChallenge[SHA256_MAXSTRSIZE];
	sha256_str(sha256(m_Proof.data(), m_Proof.size()), aChallenge, sizeof(aChallenge));
	str_copy(m_aPairingCode, aChallenge);
	const auto Now = std::chrono::steady_clock::now();
	m_PairingDeadline = Now + std::chrono::minutes(4);
	m_NextPoll = Now + std::chrono::seconds(4);
	m_State = EState::PAIRING;
	return std::string(DDFILE_UPDATE_FEED) + "/connect?request=" + aChallenge;
#else
	return {};
#endif
}

void CDDFileUpdate::CancelPairing()
{
	if(m_pRequest)
		m_pRequest->Abort();
	m_pRequest.reset();
	RequireSignIn();
}

void CDDFileUpdate::RequireSignIn()
{
	m_Proof.clear();
	m_aPairingCode[0] = '\0';
	m_State = EState::SIGN_IN_REQUIRED;
}

void CDDFileUpdate::Start(IHttp &Http, IStorage &Storage)
{
	if(m_State != EState::AVAILABLE)
		return;
	if(m_FromInbox)
	{
		Stage(InstallRoot() / L"updates" / ARCHIVE, false);
		return;
	}
#if defined(DDFILE_UPDATE_FEED)
	const auto Root = InstallRoot() / UPDATES;
	std::error_code Error;
	fs::create_directory(Root, Error);
	m_ArchivePath = Root / ("download-" + UniqueSuffix() + ".zip");
	const auto Name = windows_wide_to_utf8(m_ArchivePath.c_str());
	if(Error || !IsOrdinary(Root, true) || !Name)
	{
		m_State = EState::FAILED;
		return;
	}
	const std::string Url = std::string(FEED) + m_Version + "/DDFile-Client-windows.zip";
	m_pRequest = HttpGetFile(Url.c_str(), &Storage, Name->c_str(), IStorage::TYPE_ABSOLUTE);
	m_pRequest->HeaderString("Authorization", ("Bearer " + m_Proof).c_str());
	m_pRequest->Timeout(CTimeout{5000, 180000, 1024, 15});
	m_pRequest->MaxResponseSize(MAX_ARCHIVE);
	m_pRequest->SkipByFileTime(false);
	m_pRequest->FailOnErrorStatus(false);
	m_pRequest->ValidateBeforeOverwrite(true);
	Http.Run(m_pRequest);
	m_State = EState::DOWNLOADING;
#else
	(void)Http;
	(void)Storage;
#endif
}

void CDDFileUpdate::Stage(fs::path Package, bool RemovePackage)
{
	m_State = EState::STAGING;
	m_Stage = std::async(std::launch::async, StageArchive, std::move(Package), RemovePackage, m_Version, m_Sha256);
}

void CDDFileUpdate::Tick(IHttp &Http)
{
	if(m_State == EState::IDLE)
		Retry(Http);
	if(m_State == EState::STAGING && m_Stage.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
	{
		m_Ready = m_Stage.get();
		m_State = m_Ready.empty() ? EState::FAILED : EState::READY;
	}
	const bool Pairing = m_State == EState::PAIRING;
	if(Pairing)
	{
		const auto Now = std::chrono::steady_clock::now();
		if(Now >= m_PairingDeadline)
		{
			CancelPairing();
			return;
		}
		if(!m_pRequest && Now >= m_NextPoll)
			CheckFeed(Http);
	}
	if(!m_pRequest || !m_pRequest->Done())
		return;
	const auto Request = std::exchange(m_pRequest, nullptr);
	const bool Finished = Request->State() == EHttpState::DONE;
	const int Status = Finished ? Request->StatusCode() : 0;
	const bool Accepted = Status == 200;
	if(m_State == EState::DOWNLOADING && Finished)
		Request->OnValidation(Accepted);
	if(Status == 401 || Status == 403)
	{
		if(Pairing && Status == 401)
			m_NextPoll = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		else
		{
#if defined(DDFILE_UPDATE_FEED)
			if(!Pairing)
				DeleteFileW((InstallRoot() / UPDATES / PREVIEW_CREDENTIAL).c_str());
#endif
			RequireSignIn();
		}
		return;
	}
	if(m_State == EState::DOWNLOADING)
	{
		if(Accepted && Request->State() == EHttpState::DONE)
			Stage(m_ArchivePath, true);
		else
			m_State = EState::FAILED;
		return;
	}
	unsigned char *pData = nullptr;
	size_t Length = 0;
	if(Accepted)
		Request->Result(&pData, &Length);
	if(!Accepted && Pairing)
		m_NextPoll = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	else if(!Accepted)
		m_State = EState::UNAVAILABLE;
	else if(!ReadManifest(pData, Length))
		m_State = EState::FAILED;
#if defined(DDFILE_UPDATE_FEED)
	else if(Pairing)
	{
		StorePreviewProof(m_Proof);
		m_aPairingCode[0] = '\0';
	}
#endif
}

int CDDFileUpdate::Progress() const
{
	return m_pRequest ? m_pRequest->Progress() : 0;
}

const char *CDDFileUpdate::BuildInfo() const
{
	return m_aBuildInfo[0] ? m_aBuildInfo : BUILD_INFO;
}

bool CDDFileUpdate::PrepareRestart() const
{
	if(m_State != EState::READY || !IsOrdinary(m_Ready, false))
		return false;
	gs_Restart = m_Ready;
	return true;
}

bool CDDFileUpdate::LaunchPending()
{
	if(!gs_Restart.empty() && StartExe(gs_Restart))
		return true;
	return StartExe(RunningExe());
}

bool CDDFileUpdate::LaunchInstalled(int NumArgs, const char **ppArgs)
{
	const auto Root = InstallRoot() / UPDATES;
	if(!IsOrdinary(Root, true))
		return false;
	const auto Slot = ReadSmall(Root / L"active", 64);
	if(!Slot)
		return false;
	const auto Version = SlotVersion(*Slot);
	if(!Version || *Version <= *ParseVersion(CLIENT_RELEASE_VERSION) || !IsOrdinary(Root / *Slot, true))
		return false;
	return StartExe(Root / *Slot / EXE, windows_args_to_wide(ppArgs, NumArgs));
}

void CDDFileUpdate::ConfirmRunning()
{
	const auto Directory = RunningExe().parent_path();
	const auto Root = Directory.parent_path();
	if(Root.filename() != UPDATES || !IsOrdinary(Root, true) || !IsOrdinary(Directory, true))
		return;
	const auto Slot = ReadSmall(Directory / L".pending", 64);
	if(!Slot || fs::path(*Slot) != Directory.filename() || SlotVersion(*Slot) != ParseVersion(CLIENT_RELEASE_VERSION))
		return;
	const HANDLE Lock = CreateFileW((Root / L"lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if(Lock == INVALID_HANDLE_VALUE)
		return;
	const auto Current = ReadSmall(Root / L"active", 64);
	const auto CurrentVersion = Current ? SlotVersion(*Current) : std::nullopt;
	const auto NewMarker = Root / ("active-" + UniqueSuffix());
	if((!CurrentVersion || *CurrentVersion < *ParseVersion(CLIENT_RELEASE_VERSION)) &&
		WriteMarker(NewMarker, *Slot) &&
		MoveFileExW(NewMarker.c_str(), (Root / L"active").c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
	{
		DeleteFileW((Directory / L".pending").c_str());
		log_info("ddfile/update", "activated version %s", CLIENT_RELEASE_VERSION);
	}
	DeleteFileW(NewMarker.c_str());
	CloseHandle(Lock);
}

#endif
