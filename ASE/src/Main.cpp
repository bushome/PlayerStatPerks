// PlayerStatPerks - player base stats and per-level stat gains by permission group.
//
// ARK: Survival Evolved build, against ArkServerApi (AseApi). Players are identified by Steam ID.
//
// Groups come from the Permissions plugin and can be permanent, tribe or timed groups. Each group in
// config.json sets per-level stat multipliers and base stats; a player's groups stack by priority.
// /perks shows a player what they currently get.
//
// There are no gameplay hooks. ArkApi's one-second timer drives a scan of the online players every
// PollInterval_Seconds. A player's stats are (re)applied when
//   * a new character body shows up (login, respawn), after SpawnSettle_Seconds,
//   * their resolved group set differs on the periodic recheck every GroupRecheck_Seconds. The ASE
//     Permissions plugin has no group-change notification, so this catches both a group being
//     added (e.g. permissions.addtimed from an ArkShop kit) and a timed group expiring,
//   * the game has overwritten the values this plugin wrote (fingerprint mismatch).
// Values are always computed from the class defaults and the server's stat multipliers, never from
// the live component, so re-applying can never compound and nothing stale survives a save/load.
//
// Everything here runs on the game thread (the timer callback and the chat/console/RCON commands),
// so the globals below need no locking.

#include <bit> // ArkServerApi's UE.h uses std::bit_cast without including <bit>

#include "API/ARK/Ark.h"
#include "Logger/Logger.h"
#include "Tools.h"

#include <fstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "PermissionsApi.h"
#include "PerkLogic.h"
#include "PluginGuards.h"

#ifndef PROJECT_NAME
#define PROJECT_NAME "PlayerStatPerks"
#endif

namespace
{
	bool g_initialized = false;
	using namespace StatPerks;

	constexpr const char* kReloadCommand = PROJECT_NAME ".Reload";
	constexpr const char* kTimerId = PROJECT_NAME "_Timer";

	Settings g_settings;
	bool g_settings_loaded = false;
	std::string g_registered_chat_command;
	PluginGuards::Registration g_chat_command; // the perks chat command; replaced when the config renames it
	long long g_clock = 0;   // seconds since load, advanced by the timer callback

	struct PlayerState
	{
		AShooterCharacter* character = nullptr;
		long long first_seen = 0;
		long long last_group_check = 0;
		bool applied = false;
		long long last_seen_poll = 0;
		std::string signature;
		EmptyGroupsWait empty_groups;
		bool error_reported = false;
		Effective effective;
		std::array<float, StatCount> expected_gain{};
		std::array<float, StatCount> expected_base{};

		// For a new character, or none (dead). The wait for an empty group list carries over, so a player who
		// really is in no group doesn't wait again after every respawn.
		void StartOver()
		{
			PlayerState fresh;
			fresh.empty_groups = empty_groups;
			fresh.last_seen_poll = g_clock;
			*this = std::move(fresh);
		}
	};
	std::unordered_map<uint64, PlayerState> g_players;   // key: Steam ID

	// GetPlayerGroups is looked up in Permissions.dll at runtime (see PermissionsApi.h). ArkApi may load
	// this plugin before Permissions, so this returns nullptr until it is available.
	PermissionsApi::GetPlayerGroupsFn PermissionsGetPlayerGroups()
	{
		static bool reported = false;
		const PermissionsApi::Result result = PermissionsApi::Resolve();
		if (result.status == PermissionsApi::Status::Ready)
			return result.get_player_groups;
		if (result.status == PermissionsApi::Status::MissingExport && !reported)
		{
			reported = true;
			Log::GetLog()->error("Permissions.dll is loaded but does not export {}; player stats are left alone",
				PermissionsApi::kGetPlayerGroups);
		}
		return nullptr;
	}

	FString ToFString(const std::string& text)
	{
		return FString(ArkApi::Tools::Utf8Decode(text).c_str());
	}

	// ------------------------------------------------------------------------------------------
	// Config
	// ------------------------------------------------------------------------------------------

	Settings LoadSettings()
	{
		const std::string path = ArkApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/" PROJECT_NAME "/config.json";

		std::ifstream file(path);
		if (!file.is_open())
			throw std::runtime_error("cannot open " + path);

		nlohmann::json root;
		try
		{
			// Last argument: allow // and /* */ comments in config.json.
			root = nlohmann::json::parse(file, nullptr, true, true);
		}
		catch (const nlohmann::json::exception& error)
		{
			throw std::runtime_error(std::string("config.json is not valid JSON: ") + error.what());
		}

		return ParseSettings(root);
	}

	void PerksChat(AShooterPlayerController* player_controller, FString* message, EChatSendMode::Type mode);

	void RegisterChatCommand()
	{
		if (g_registered_chat_command == g_settings.perks_command)
			return;
		g_chat_command.Reset(); // the old name goes before the new one is added
		g_chat_command = PluginGuards::ChatCommand(ToFString(g_settings.perks_command), &PerksChat);
		g_registered_chat_command = g_settings.perks_command;
	}

	bool ReloadSettings(std::string& error)
	{
		try
		{
			Settings loaded = LoadSettings();

			for (const std::string& warning : loaded.warnings)
				Log::GetLog()->warn("Config: {}", warning);

			Log::GetLog()->info("Config loaded: {} permission group(s), stacking {}, poll every {}s, group recheck every {}s",
				loaded.groups.size(), loaded.stack_groups ? "on" : "off",
				loaded.poll_interval_seconds, loaded.group_recheck_seconds);

			g_settings = std::move(loaded);
			g_settings_loaded = true;
			RegisterChatCommand();

			// Force every online player to be recalculated with the new settings on the next poll.
			for (auto& [id, state] : g_players)
			{
				state.applied = false;
				state.signature.clear();
			}
			return true;
		}
		catch (const std::exception& exception)
		{
			error = exception.what();
			return false;
		}
	}

	// ------------------------------------------------------------------------------------------
	// Groups
	// ------------------------------------------------------------------------------------------

	std::vector<std::string> GetGroups(PermissionsApi::GetPlayerGroupsFn get_player_groups, uint64 steam_id)
	{
		std::vector<std::string> out;
		const TArray<FString> groups = get_player_groups(steam_id);
		out.reserve(static_cast<size_t>(groups.Num()));
		for (const FString& group : groups)
			out.push_back(group.ToString());
		return out;
	}

	// ------------------------------------------------------------------------------------------
	// Applying stats
	// ------------------------------------------------------------------------------------------

	float* GameModeStatArray(const char* field)
	{
		AShooterGameMode* game_mode = ArkApi::GetApiUtils().GetShooterGameMode();
		return game_mode != nullptr ? GetNativePointerField<float*>(game_mode, field) : nullptr;
	}

	UPrimalCharacterStatusComponent* StatusOf(AShooterCharacter* character)
	{
		return character != nullptr ? character->MyCharacterStatusComponentField() : nullptr;
	}

	// True when the live component still holds what this plugin last wrote.
	bool FingerprintMatches(UPrimalCharacterStatusComponent* status, const PlayerState& state)
	{
		const float* gain = status->AmountMaxGainedPerLevelUpValueField()();
		const float* base = status->BaseLevelMaxStatusValuesField()();
		for (int s = 0; s < StatCount; ++s)
		{
			const int i = Stats()[s].game_index;
			if (gain[i] != state.expected_gain[s] || base[i] != state.expected_base[s])
				return false;
		}
		return true;
	}

	bool Apply(AShooterCharacter* character, PlayerState& state)
	{
		UPrimalCharacterStatusComponent* status = StatusOf(character);
		if (status == nullptr)
			return false;

		UClass* status_class = status->ClassField();
		auto* defaults = status_class != nullptr
			? static_cast<UPrimalCharacterStatusComponent*>(status_class->GetDefaultObject(true))
			: nullptr;
		const float* ini_per_level = GameModeStatArray("AShooterGameMode.PerLevelStatsMultiplier_Player");
		const float* ini_base = GameModeStatArray("AShooterGameMode.PlayerBaseStatMultipliers");
		if (defaults == nullptr || ini_per_level == nullptr || ini_base == nullptr)
			return false;

		const float* default_max = defaults->MaxStatusValuesField()();
		const float* default_gain = defaults->AmountMaxGainedPerLevelUpValueField()();

		float* max_values = status->MaxStatusValuesField()();
		float* base_values = status->BaseLevelMaxStatusValuesField()();
		float* gain_values = status->AmountMaxGainedPerLevelUpValueField()();
		float* current_values = status->CurrentStatusValuesField()();
		// char in AseApi 3.56, unsigned char in newer AseApi and on ASA: read as unsigned either way
		const unsigned char* points = reinterpret_cast<const unsigned char*>(status->NumberOfLevelUpPointsAppliedField()());

		const Effective& eff = state.effective;
		for (int s = 0; s < StatCount; ++s)
		{
			const StatInfo& info = Stats()[s];
			const int i = info.game_index;

			// Game.ini entries that are not set read as 0 here, and the game treats 0 as "use the default"
			// of 1 (an unset PerLevelStatsMultiplier_Player[9] still gives speed per point). Do the same, or
			// stats without a Game.ini line would be recomputed with a multiplier of 0.
			const double base_multiplier = ini_base[i] > 0.f ? ini_base[i] : 1.0;
			const double per_level_multiplier = ini_per_level[i] > 0.f ? ini_per_level[i] : 1.0;
			const double vanilla_base = static_cast<double>(default_max[i]) * base_multiplier;
			const double base = eff.base_stats[s]
				? ToEngineBase(static_cast<Stat>(s), *eff.base_stats[s], default_max[i])
				: vanilla_base;
			const double gain = static_cast<double>(default_gain[i]) * eff.multipliers[s];
			const double spent = static_cast<double>(static_cast<unsigned char>(points[i]));
			// The game scales the whole stat by PlayerBaseStatMultipliers, level points included:
			// (100 + 12 x 10 x 1.75) x 1.5 = 465 weight, verified against the game's own value on a transfer.
			// A configured BaseStats value is the level-1 value as shown, so it is not multiplied again.
			const double new_max = base + spent * gain * per_level_multiplier * base_multiplier;

			const float old_max = max_values[i];
			base_values[i] = static_cast<float>(base);
			gain_values[i] = static_cast<float>(gain);   // so the game's own level-ups use the new gain
			max_values[i] = static_cast<float>(new_max);

			if (info.scales_current)
				current_values[i] = old_max > 0.f ? current_values[i] / old_max * max_values[i] : max_values[i];
			else if (i != EPrimalCharacterStatusValue::Weight)
				current_values[i] = max_values[i];   // speed, crafting, fortitude

			state.expected_gain[s] = gain_values[i];
			state.expected_base[s] = base_values[i];
		}

		status->UpdateWeightStat(false);
		status->ServerSyncReplicatedValues();

		TArray<float> net_max;
		TArray<float> net_base;
		for (int i = 0; i < EPrimalCharacterStatusValue::MAX; ++i)
		{
			net_max.Add(max_values[i]);
			net_base.Add(base_values[i]);
		}
		status->NetSyncMaxStatusValues(&net_max, &net_base);
		return true;
	}

	// ------------------------------------------------------------------------------------------
	// Polling
	// ------------------------------------------------------------------------------------------

	void UpdatePlayer(PermissionsApi::GetPlayerGroupsFn get_player_groups, AShooterCharacter* character, uint64 steam_id,
		PlayerState& state)
	{
		if (state.character != character)   // login or respawn
		{
			state.StartOver();
			state.character = character;
			state.first_seen = g_clock;
		}
		if (g_clock - state.first_seen < g_settings.spawn_settle_seconds)
			return;

		UPrimalCharacterStatusComponent* status = StatusOf(character);
		if (status == nullptr)
			return;

		bool need_apply = !state.applied || !FingerprintMatches(status, state);

		if (need_apply || g_clock - state.last_group_check >= g_settings.group_recheck_seconds)
		{
			state.last_group_check = g_clock;
			const std::vector<std::string> groups = GetGroups(get_player_groups, steam_id);
			const bool first_empty = groups.empty() && state.empty_groups.since < 0;
			if (state.empty_groups.ShouldWait(groups.empty(), g_clock))
			{
				if (first_empty)
					Log::GetLog()->info("Permissions has no groups for {} yet; waiting up to {} s before using Default",
						steam_id, static_cast<long long>(EmptyGroupsWait::kSeconds));
				if (!state.applied)
					return;   // what this character should have isn't known yet
				// Already applied: the groups known so far stay in force.
			}
			else
			{
				Effective effective = Resolve(g_settings, groups);
				std::string signature = effective.Signature();
				if (signature != state.signature)
					need_apply = true;
				state.effective = std::move(effective);
				state.signature = std::move(signature);
			}
		}

		if (need_apply)
		{
			state.applied = Apply(character, state);
			if (state.applied)
				Log::GetLog()->info("Applied [{}] to {}", StatPerks::detail::JoinGroups(state.effective), steam_id);
		}
	}

	void Poll(PermissionsApi::GetPlayerGroupsFn get_player_groups)
	{
		UWorld* world = ArkApi::GetApiUtils().GetWorld();
		if (world == nullptr)
			return;

		for (auto& weak_controller : world->PlayerControllerListField())
		{
			auto* player_controller = static_cast<AShooterPlayerController*>(weak_controller.Get());
			if (player_controller == nullptr)
				continue;

			const uint64 steam_id = ArkApi::IApiUtils::GetSteamIdFromController(player_controller);
			if (steam_id == 0)
				continue;

			AShooterCharacter* character = player_controller->GetPlayerCharacter();
			if (character == nullptr || character->IsDead())
			{
				if (const auto known = g_players.find(steam_id); known != g_players.end())
					known->second.StartOver();
				continue;
			}

			PlayerState& state = g_players[steam_id];
			state.last_seen_poll = g_clock;
			try
			{
				UpdatePlayer(get_player_groups, character, steam_id, state);
			}
			catch (const std::exception& exception)
			{
				// One player's error doesn't hold up the others. Reported once per character, not on every poll.
				if (!std::exchange(state.error_reported, true))
					Log::GetLog()->error("Stat update failed for {}: {}", steam_id, exception.what());
			}
		}

		// Forget players who left.
		std::erase_if(g_players, [](const auto& player) { return player.second.last_seen_poll != g_clock; });
	}

	void OnTimer()
	{
		++g_clock;
		if (!g_settings_loaded || g_clock % g_settings.poll_interval_seconds != 0)
			return;

		try
		{
			const PermissionsApi::GetPlayerGroupsFn get_player_groups = PermissionsGetPlayerGroups();
			if (get_player_groups == nullptr)
				return;   // nothing to resolve groups with yet
			Poll(get_player_groups);
		}
		catch (const std::exception& exception)
		{
			Log::GetLog()->error("Stat update failed: {}", exception.what());
		}
	}

	// ------------------------------------------------------------------------------------------
	// Commands
	// ------------------------------------------------------------------------------------------

	void PerksChat(AShooterPlayerController* player_controller, FString* /*message*/, EChatSendMode::Type /*mode*/)
	{
		const PermissionsApi::GetPlayerGroupsFn get_player_groups = PermissionsGetPlayerGroups();
		if (player_controller == nullptr || !g_settings_loaded || get_player_groups == nullptr)
			return;

		const uint64 steam_id = ArkApi::IApiUtils::GetSteamIdFromController(player_controller);
		const Effective effective = Resolve(g_settings, GetGroups(get_player_groups, steam_id));
		const FString text = ToFString(FormatPerks(g_settings.perks_message.text, effective));
		const Message& message = g_settings.perks_message;

		if (message.send_in_chat)
			ArkApi::GetApiUtils().SendChatMessage(player_controller, ToFString(g_settings.sender), L"{}", *text);
		else
			ArkApi::GetApiUtils().SendNotification(player_controller, FLinearColor(message.r, message.g, message.b, 1.f),
				1.f, 10.f, nullptr, L"{}", *text);
	}

	void ReloadConsole(APlayerController* player_controller, FString* /*command*/, bool /*write_to_log*/)
	{
		auto* shooter_controller = static_cast<AShooterPlayerController*>(player_controller);
		if (shooter_controller == nullptr || !shooter_controller->bIsAdmin()())
			return;

		std::string error;
		if (ReloadSettings(error))
		{
			ArkApi::GetApiUtils().SendServerMessage(shooter_controller, FColorList::Green, "PlayerStatPerks: config reloaded");
		}
		else
		{
			Log::GetLog()->error("Config reload failed: {}", error);
			ArkApi::GetApiUtils().SendServerMessage(shooter_controller, FColorList::Red, "PlayerStatPerks: reload failed - {}", error);
		}
	}

	void ReloadRcon(RCONClientConnection* rcon_connection, RCONPacket* rcon_packet, UWorld* /*world*/)
	{
		FString reply;

		std::string error;
		if (ReloadSettings(error))
		{
			reply = "PlayerStatPerks: config reloaded";
		}
		else
		{
			Log::GetLog()->error("Config reload failed: {}", error);
			reply = FString(("PlayerStatPerks: reload failed - " + error).c_str());
		}

		rcon_connection->SendMessageW(rcon_packet->Id, 0, &reply);
	}
} // namespace

namespace
{
	// Everything registered with the API at load (PluginGuards.h). Destroying it removes the
	// reload commands and the timer. The chat command is g_chat_command, since reload renames it.
	std::vector<PluginGuards::Registration> g_registrations;
} // namespace

// Called by ArkApi when the plugin is loaded.
extern "C" __declspec(dllexport) void Plugin_Init()
{
	if (g_initialized)
		return;
	Log::Get().Init(PROJECT_NAME);

	std::string error;
	if (!ReloadSettings(error))
	{
		Log::GetLog()->error("Config not loaded: {}", error);
		Log::GetLog()->error("Player stats are left alone until config.json is fixed and {} is run", kReloadCommand);
	}

	g_registrations.push_back(PluginGuards::ConsoleCommand(kReloadCommand, &ReloadConsole));
	g_registrations.push_back(PluginGuards::RconCommand(kReloadCommand, &ReloadRcon));
	g_registrations.push_back(PluginGuards::TimerCallback(kTimerId, &OnTimer));
	g_initialized = true;
}

// Called by ArkApi when the plugin is unloaded.
extern "C" __declspec(dllexport) void Plugin_Unload()
{
	// No g_initialized check: ArkApi also calls this after a failed init, and everything here is safe then.
	g_initialized = false;
	g_registrations.clear(); // removes the reload commands and the timer
	g_chat_command.Reset();

	g_registered_chat_command.clear();
	g_players.clear();
}
