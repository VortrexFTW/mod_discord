#include "pch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <functional>
#include <memory>
#include <algorithm>

#include <SDKHelper.h>

#include <dpp.h>

// The modules internal name (Also used for the namespace name)
MODULE_MAIN("discord");

// -------------------------------------------------------------------------
// This module wraps the DPP discord library and exposes a script-facing
// Discord bot framework to GTA Connected scripts.
//
// Threading model
// ----------------
// DPP runs the gateway (websocket) connection and REST requests on its own
// background/worker threads. The GTA Connected script engine is not assumed
// to be safe to call into from any thread other than the one running script
// code. To keep this safe, every DPP callback (event handlers, REST
// completion callbacks) only ever copies plain/owned DPP data into a
// std::function and pushes it onto a mutex protected queue - it never
// touches the scripting SDK (which builds/frees script-visible values and
// calls back into script functions). Scripts must call
// module.discord.poll() once per server tick; poll() drains the queue and
// does all of the SDK/script work on the calling (main) thread.
// -------------------------------------------------------------------------

using IArgumentPtr = Galactic3D::Strong<Galactic3D::Interfaces::IArgument>;
using IDictionaryPtr = Galactic3D::Strong<Galactic3D::Interfaces::IDictionary>;
using IArrayPtr = Galactic3D::Strong<Galactic3D::Interfaces::IArray>;
using IFunctionPtr = Galactic3D::Strong<Galactic3D::Interfaces::IFunction>;

// Needed because Module SDK does not have a way to trigger an event, so we need to grab the "triggerEvent" function from the scripting interface.
// Scripts will need to call module.discord.getTriggerEvent(triggerEvent) to hand the triggerEvent function over to this module so it can be used.
Galactic3D::Strong<Galactic3D::Interfaces::IFunction> g_TriggerEventFunction;

// -------------------------------------------------------------------------
// Classes
// -------------------------------------------------------------------------

SDK::Class g_ConnectionClass;
SDK::Class g_UserClass;
SDK::Class g_GuildClass;
SDK::Class g_GuildMemberClass;
SDK::Class g_ChannelClass;
SDK::Class g_RoleClass;
SDK::Class g_MessageClass;
SDK::Class g_InteractionClass;

// -------------------------------------------------------------------------
// Global bot state
// -------------------------------------------------------------------------

static std::unique_ptr<dpp::cluster> g_pBot;
static bool g_bReady = false;

static std::mutex g_QueueMutex;
static std::deque<std::function<void()>> g_EventQueue;

static void QueueMainThread(std::function<void()> Fn)
{
	std::lock_guard<std::mutex> Lock(g_QueueMutex);
	g_EventQueue.push_back(std::move(Fn));
}

// -------------------------------------------------------------------------
// Small helpers
// -------------------------------------------------------------------------

static dpp::snowflake CheckSnowflake(SDK::State& State, size_t Index)
{
	const char* psz = State.CheckString(Index);
	return dpp::snowflake((uint64_t)strtoull(psz, nullptr, 10));
}

// Converts parsed JSON into an engine value (dictionary/array/string/...).
static SDK::Argument JsonToArgument(const dpp::json& j)
{
	if (j.is_object())
	{
		SDK::DictionaryValue Dict;
		for (auto it = j.begin(); it != j.end(); ++it)
		{
			SDK::Argument Value = JsonToArgument(it.value());
			Dict.Set(it.key().c_str(), Value.m_pArgument);
		}
		return Dict;
	}
	if (j.is_array())
	{
		SDK::ArrayValue Array;
		for (const auto& Item : j)
		{
			SDK::Argument Value = JsonToArgument(Item);
			Array.Insert(Value);
		}
		return Array;
	}
	if (j.is_string())
	{
		const std::string& Str = j.get_ref<const std::string&>();
		return SDK::StringValue(Str.c_str(), Str.size());
	}
	if (j.is_boolean())
		return SDK::BooleanValue(j.get<bool>());
	if (j.is_number_integer())
		return SDK::NumberValue(j.get<int64_t>());
	if (j.is_number())
		return SDK::NumberValue(j.get<double>());
	return SDK::NullValue();
}

// The engine doesn't convert objects passed to methods of module classes
// (interaction.reply({...}), guild.bulkRegisterCommands([{...}]) and so on):
// they arrive as raw "jsvalue"s that are neither dictionaries nor readable.
// Scripts pass JSON.stringify(value) instead, and this turns that string back
// into a real dictionary/array. Any other argument is returned unchanged.
//
// bObjectOnly: only convert a string holding a JSON object. Used where a plain
// string is also valid (message content), so ordinary text - even text that
// is valid JSON, like "123" - is never mistaken for a message object.
static IArgumentPtr ResolveJsonArgument(IArgumentPtr Arg, bool bObjectOnly)
{
	if (Arg.IsNull() || !Arg->IsString())
		return Arg;

	const char* psz = nullptr;
	size_t Len = 0;
	if (Galactic3D::Failed(Arg->ToString(&psz, &Len)) || psz == nullptr)
		return Arg;

	std::string Str(psz, Len);
	size_t First = Str.find_first_not_of(" \t\r\n");
	if (First == std::string::npos || (Str[First] != '{' && (bObjectOnly || Str[First] != '[')))
		return Arg;

	dpp::json j = dpp::json::parse(Str, nullptr, false);
	if (j.is_discarded() || (bObjectOnly && !j.is_object()))
		return Arg;

	return JsonToArgument(j).m_pArgument;
}

static bool TryGetDictValue(IDictionaryPtr pDict, const char* pszKey, IArgumentPtr& OutValue)
{
	if (pDict.IsNull())
		return false;
	IArgumentPtr Value;
	Galactic3D::Result r = pDict->Get(pszKey, &Value);
	if (Galactic3D::Failed(r) || Value.IsNull() || Value->IsNull())
		return false;
	OutValue = Value;
	return true;
}

static bool TryGetDict(IDictionaryPtr pParent, const char* pszKey, IDictionaryPtr& OutDict)
{
	IArgumentPtr Value;
	if (!TryGetDictValue(pParent, pszKey, Value) || !Value->IsDictionary())
		return false;
	IDictionaryPtr Dict;
	if (Galactic3D::Failed(Value->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&Dict)))
		return false;
	OutDict = Dict;
	return true;
}

static bool TryGetArray(IDictionaryPtr pParent, const char* pszKey, IArrayPtr& OutArray)
{
	IArgumentPtr Value;
	if (!TryGetDictValue(pParent, pszKey, Value) || !Value->IsArray())
		return false;
	IArrayPtr Array;
	if (Galactic3D::Failed(Value->GetInterface(Galactic3D::Interfaces::ID_Array, (void**)&Array)))
		return false;
	OutArray = Array;
	return true;
}

static bool TryGetString(IDictionaryPtr pDict, const char* pszKey, std::string& OutStr)
{
	IArgumentPtr Value;
	if (!TryGetDictValue(pDict, pszKey, Value))
		return false;
	const char* psz = nullptr;
	size_t Len = 0;
	if (Galactic3D::Failed(Value->ToString(&psz, &Len)) || psz == nullptr)
		return false;
	OutStr.assign(psz, Len);
	return true;
}

static bool TryGetBool(IDictionaryPtr pDict, const char* pszKey, bool& OutVal)
{
	IArgumentPtr Value;
	if (!TryGetDictValue(pDict, pszKey, Value))
		return false;
	Galactic3D::Result r = Value->ToBoolean();
	if (Galactic3D::Failed(r))
		return false;
	OutVal = (r == Galactic3D::RESULT_TRUE);
	return true;
}

static bool TryGetInt(IDictionaryPtr pDict, const char* pszKey, int64_t& OutVal)
{
	IArgumentPtr Value;
	if (!TryGetDictValue(pDict, pszKey, Value))
		return false;
	if (Galactic3D::Failed(Value->ToInt64(OutVal)))
		return false;
	return true;
}

static bool TryGetDouble(IDictionaryPtr pDict, const char* pszKey, double& OutVal)
{
	IArgumentPtr Value;
	if (!TryGetDictValue(pDict, pszKey, Value))
		return false;
	if (Galactic3D::Failed(Value->ToDouble(OutVal)))
		return false;
	return true;
}

// Callback set by module.discord.setNextCallback(), consumed by the next
// discord.* method call that accepts a callback.
//
// Why: the engine doesn't convert function arguments passed to methods of
// module classes (connection.getGuild(), guild.bulkRegisterCommands(),
// interaction.deferReply() and so on). There, the argument arrives as a raw
// "jsvalue": CheckFunction() fails at every index, IsFunction() is false and
// ToFunction() crashes the server. Free functions (module.discord.*) do get
// converted functions, so scripts hand the callback over through a free
// function right before the method call:
//
//     module.discord.setNextCallback(callback);
//     guild.bulkRegisterCommands(definitions);
//     module.discord.clearNextCallback();
static IFunctionPtr g_NextCallback;

// An optional trailing script callback function - the last argument to most
// discord.* calls. Uses the argument at Index if the engine resolves it as a
// function (free functions, or a future engine with the method bug fixed),
// otherwise takes the pending callback from setNextCallback(). Returns a null
// Strong<IFunction> when neither is available.
//
// Only CheckFunction() may touch the argument. GetArgument() on the same slot
// either breaks a later CheckFunction() or, in a method, crashes in
// ToFunction(), so never inspect it any other way.
static IFunctionPtr OptionalCallback(SDK::State& State, Galactic3D::Interfaces::INativeState* pState, int32_t argc, size_t Index)
{
	IFunctionPtr pPending = g_NextCallback;
	g_NextCallback = IFunctionPtr();

	if ((int32_t)Index < argc)
	{
		Galactic3D::Strong<Galactic3D::Interfaces::IFunction> pFunction;
		if (pState->CheckFunction(Index, &pFunction) && !pFunction.IsNull())
			return pFunction;

		if (pPending.IsNull())
		{
			std::string Message = "discord: argument " + std::to_string(Index) + " isn't usable as a callback (methods can't receive functions), use module.discord.setNextCallback() instead";
			SDK::Log(Galactic3D::Interfaces::LogPriority::Warn, Message.c_str());
		}
	}

	return pPending;
}

// -------------------------------------------------------------------------
// REST completion -> script callback marshalling
//
// Every discord.* call that performs a REST request accepts an optional
// trailing script callback, invoked as callback(error, result) once the
// request completes. DPP invokes our lambda on one of its own worker
// threads, so we only copy the (plain, copyable) confirmation_callback_t
// and queue the actual script call for poll() to run later.
// -------------------------------------------------------------------------

typedef std::function<void(SDK::ArrayValue&, const dpp::confirmation_callback_t&)> ResultBuilder;

static void NoResultBuilder(SDK::ArrayValue&, const dpp::confirmation_callback_t&)
{
}

static dpp::command_completion_event_t MakeCompletion(IFunctionPtr pCallback, ResultBuilder BuildResult = &NoResultBuilder)
{
	return [pCallback, BuildResult](const dpp::confirmation_callback_t& cc) {
		// A failed request without a script callback would otherwise fail silently
		if (pCallback.IsNull())
		{
			if (cc.is_error())
			{
				std::string Message = "discord: REST request failed (HTTP " + std::to_string(cc.http_info.status) + "): " + cc.get_error().message;
				QueueMainThread([Message]() {
					SDK::Log(Galactic3D::Interfaces::LogPriority::Warn, Message.c_str());
				});
			}
			return;
		}

		QueueMainThread([pCallback, cc, BuildResult]() {
			SDK::ArrayValue Args;

			if (cc.is_error())
			{
				dpp::error_info Err = cc.get_error();
				const std::string& Message = !Err.human_readable.empty() ? Err.human_readable : Err.message;
				SDK::StringValue ErrValue(Message.empty() ? "Discord API error" : Message.c_str());
				Args.Insert(ErrValue);

				SDK::NullValue Null;
				Args.Insert(Null);
			}
			else
			{
				SDK::NullValue NoErr;
				Args.Insert(NoErr);

				BuildResult(Args, cc);
			}

			SDK::ArrayValue ReturnArgs;
			GALACTIC_CALL(pCallback->Call(Args.m_pArray, ReturnArgs.m_pArray));
		});
	};
}

// Sets a single voice flag ("mute" or "deaf") on a guild member. D++'s
// guild_edit_member() always sends mute and deaf together, so editing one
// through it resets the other - this PATCHes only the requested field.
static void EditMemberVoiceFlag(dpp::snowflake GuildId, dpp::snowflake UserId, const char* pszField, bool bValue, dpp::command_completion_event_t Callback)
{
	dpp::json Body;
	Body[pszField] = bValue;

	dpp::cluster* pBot = g_pBot.get();
	pBot->post_rest(API_PATH "/guilds", GuildId.str(), "members/" + UserId.str(), dpp::m_patch, Body.dump(), [pBot, GuildId, UserId, Callback](dpp::json& j, const dpp::http_request_completion_t& http) {
		if (Callback)
			Callback(dpp::confirmation_callback_t(pBot, dpp::guild_member().fill_from_json(&j, GuildId, UserId), http));
	});
}

// -------------------------------------------------------------------------
// Script events (discord -> script). Always dispatched from poll().
// -------------------------------------------------------------------------

typedef std::function<void(SDK::ArrayValue&)> EventArgsBuilder;

static void FireEvent(const char* pszEventName, EventArgsBuilder BuildArgs = [](SDK::ArrayValue&) {})
{
	std::string EventName(pszEventName);

	QueueMainThread([EventName, BuildArgs]() {
		if (g_TriggerEventFunction.IsNull())
			return;

		SDK::ArrayValue Args;

		SDK::StringValue Name(EventName.c_str());
		Args.Insert(Name);

		// The engine's triggerEvent(name, source, ...args) requires a source
		// argument in the second slot - this module has no element to offer as
		// one, so it always passes null there. Passing a non-Instance value
		// (e.g. the event's own string/number payload) here throws "Expected
		// Instance for argument 2" inside the engine's triggerEvent.
		SDK::NullValue Source;
		Args.Insert(Source);

		BuildArgs(Args);

		SDK::ArrayValue ReturnArgs;
		GALACTIC_CALL(g_TriggerEventFunction->Call(Args.m_pArray, ReturnArgs.m_pArray));
	});
}

// -------------------------------------------------------------------------
// Entity wrapper classes. Each one wraps a plain copy of the corresponding
// DPP value type - cheap to copy, always safe to hold onto from script.
// -------------------------------------------------------------------------

class CDiscordUser
{
public:
	dpp::user m_User;

	inline CDiscordUser(const dpp::user& User) : m_User(User) {}
};

class CDiscordRole
{
public:
	dpp::role m_Role;

	inline CDiscordRole(const dpp::role& Role) : m_Role(Role) {}
};

class CDiscordChannel
{
public:
	dpp::channel m_Channel;

	inline CDiscordChannel(const dpp::channel& Channel) : m_Channel(Channel) {}
};

class CDiscordGuild
{
public:
	dpp::guild m_Guild;

	inline CDiscordGuild(const dpp::guild& Guild) : m_Guild(Guild) {}
};

class CDiscordGuildMember
{
public:
	dpp::guild_member m_Member;

	inline CDiscordGuildMember(const dpp::guild_member& Member) : m_Member(Member) {}
};

class CDiscordMessage
{
public:
	dpp::message m_Message;

	inline CDiscordMessage(const dpp::message& Message) : m_Message(Message) {}
};

// Represents a received slash command, button click or select menu click.
// interaction_create_t (the DPP base of slashcommand_t/button_click_t/
// select_click_t) is a concrete, copyable struct whose reply()/follow_up()/
// etc. methods are const and safe to call at any later point (they go
// through the owning cluster's thread-safe REST queue), so we keep a sliced
// copy of it around rather than re-deriving reply plumbing ourselves.
class CDiscordInteraction
{
public:
	dpp::interaction_create_t m_Event;
	std::string m_Kind; // "command", "autocomplete", "button" or "select"
	std::string m_CustomId;
	std::vector<std::string> m_Values;

	inline CDiscordInteraction(const dpp::interaction_create_t& Event, std::string Kind, std::string CustomId = std::string(), std::vector<std::string> Values = {}) :
		m_Event(Event), m_Kind(std::move(Kind)), m_CustomId(std::move(CustomId)), m_Values(std::move(Values))
	{
	}
};

// Represents the single active bot connection. All state actually lives in
// the global g_pBot/g_bReady - this class exists so script has a concrete
// object to call methods on and to guard against use of a connection that
// has already been closed.
class CDiscordConnection
{
public:
};

// -------------------------------------------------------------------------
// Output value builders (DPP data -> script values)
// -------------------------------------------------------------------------

static SDK::Argument MakeUserValue(const dpp::user& User)
{
	return SDK::ClassValue<CDiscordUser, g_UserClass>(new CDiscordUser(User));
}

static SDK::Argument MakeRoleValue(const dpp::role& Role)
{
	return SDK::ClassValue<CDiscordRole, g_RoleClass>(new CDiscordRole(Role));
}

static SDK::Argument MakeChannelValue(const dpp::channel& Channel)
{
	return SDK::ClassValue<CDiscordChannel, g_ChannelClass>(new CDiscordChannel(Channel));
}

static SDK::Argument MakeGuildValue(const dpp::guild& Guild)
{
	return SDK::ClassValue<CDiscordGuild, g_GuildClass>(new CDiscordGuild(Guild));
}

static SDK::Argument MakeMemberValue(const dpp::guild_member& Member)
{
	return SDK::ClassValue<CDiscordGuildMember, g_GuildMemberClass>(new CDiscordGuildMember(Member));
}

static SDK::Argument MakeMessageValue(const dpp::message& Message)
{
	return SDK::ClassValue<CDiscordMessage, g_MessageClass>(new CDiscordMessage(Message));
}

static SDK::Argument MakeInteractionValue(const dpp::interaction_create_t& Event, const char* pszKind, const std::string& CustomId = std::string(), const std::vector<std::string>& Values = {})
{
	return SDK::ClassValue<CDiscordInteraction, g_InteractionClass>(new CDiscordInteraction(Event, pszKind, CustomId, Values));
}

// Resolves a command option's value, upgrading user/channel/role ids to
// full wrapped objects using the interaction's resolved data when possible.
static SDK::Argument CommandValueToArgument(const dpp::interaction& Command, const dpp::command_data_option& Opt)
{
	switch (Opt.type)
	{
		case dpp::co_string:
		{
			if (std::holds_alternative<std::string>(Opt.value))
				return SDK::StringValue(std::get<std::string>(Opt.value).c_str());
			break;
		}
		case dpp::co_integer:
		{
			if (std::holds_alternative<int64_t>(Opt.value))
				return SDK::NumberValue((int64_t)std::get<int64_t>(Opt.value));
			break;
		}
		case dpp::co_number:
		{
			if (std::holds_alternative<double>(Opt.value))
				return SDK::NumberValue((double)std::get<double>(Opt.value));
			break;
		}
		case dpp::co_boolean:
		{
			if (std::holds_alternative<bool>(Opt.value))
				return SDK::BooleanValue(std::get<bool>(Opt.value));
			break;
		}
		case dpp::co_user:
		{
			if (std::holds_alternative<dpp::snowflake>(Opt.value))
			{
				dpp::snowflake Id = std::get<dpp::snowflake>(Opt.value);
				try
				{
					return MakeUserValue(Command.get_resolved_user(Id));
				}
				catch (const dpp::logic_exception&)
				{
					return SDK::StringValue(Id.str().c_str());
				}
			}
			break;
		}
		case dpp::co_channel:
		{
			if (std::holds_alternative<dpp::snowflake>(Opt.value))
			{
				dpp::snowflake Id = std::get<dpp::snowflake>(Opt.value);
				try
				{
					return MakeChannelValue(Command.get_resolved_channel(Id));
				}
				catch (const dpp::logic_exception&)
				{
					return SDK::StringValue(Id.str().c_str());
				}
			}
			break;
		}
		case dpp::co_role:
		{
			if (std::holds_alternative<dpp::snowflake>(Opt.value))
			{
				dpp::snowflake Id = std::get<dpp::snowflake>(Opt.value);
				try
				{
					return MakeRoleValue(Command.get_resolved_role(Id));
				}
				catch (const dpp::logic_exception&)
				{
					return SDK::StringValue(Id.str().c_str());
				}
			}
			break;
		}
		case dpp::co_mentionable:
		case dpp::co_attachment:
		{
			if (std::holds_alternative<dpp::snowflake>(Opt.value))
				return SDK::StringValue(std::get<dpp::snowflake>(Opt.value).str().c_str());
			break;
		}
		default:
			break;
	}

	return SDK::NullValue();
}

// Slash command and autocomplete interactions carry the same option tree, but
// DPP stores them as different variant alternatives and its
// get_command_interaction() throws for autocomplete. Returns null for
// component (button/select) interactions.
static const dpp::command_interaction* GetCommandInteraction(const dpp::interaction& Interaction)
{
	if (auto pCommand = std::get_if<dpp::command_interaction>(&Interaction.data))
		return pCommand;
	if (auto pAutocomplete = std::get_if<dpp::autocomplete_interaction>(&Interaction.data))
		return pAutocomplete;
	return nullptr;
}

// Finds the option the user is currently typing into during autocomplete,
// descending through subcommands/subcommand groups.
static const dpp::command_data_option* FindFocusedOption(const std::vector<dpp::command_data_option>& Options)
{
	for (auto& Opt : Options)
	{
		if (Opt.focused)
			return &Opt;
		if (Opt.type == dpp::co_sub_command || Opt.type == dpp::co_sub_command_group)
		{
			if (auto pFound = FindFocusedOption(Opt.options))
				return pFound;
		}
	}
	return nullptr;
}

static void FlattenCommandOptions(const dpp::interaction& Command, const std::vector<dpp::command_data_option>& Options, SDK::DictionaryValue& OutDict, std::string* pSubcommand, std::string* pSubcommandGroup)
{
	for (auto& Opt : Options)
	{
		if (Opt.type == dpp::co_sub_command_group)
		{
			if (pSubcommandGroup != nullptr)
				*pSubcommandGroup = Opt.name;
			FlattenCommandOptions(Command, Opt.options, OutDict, pSubcommand, pSubcommandGroup);
		}
		else if (Opt.type == dpp::co_sub_command)
		{
			if (pSubcommand != nullptr)
				*pSubcommand = Opt.name;
			FlattenCommandOptions(Command, Opt.options, OutDict, pSubcommand, pSubcommandGroup);
		}
		else
		{
			SDK::Argument Value = CommandValueToArgument(Command, Opt);
			OutDict.Set(Opt.name.c_str(), Value);
		}
	}
}

// -------------------------------------------------------------------------
// Input value builders (script dictionaries -> DPP data)
// -------------------------------------------------------------------------

static dpp::embed BuildEmbedFromDict(IDictionaryPtr pDict)
{
	dpp::embed Embed;
	std::string s;

	if (TryGetString(pDict, "title", s))
		Embed.set_title(s);
	if (TryGetString(pDict, "description", s))
		Embed.set_description(s);
	if (TryGetString(pDict, "url", s))
		Embed.set_url(s);

	int64_t iColor;
	if (TryGetInt(pDict, "color", iColor))
	{
		Embed.set_color((uint32_t)iColor);
	}
	else if (TryGetString(pDict, "color", s))
	{
		const char* psz = s.c_str();
		if (*psz == '#')
			psz++;
		Embed.set_color((uint32_t)strtoul(psz, nullptr, 16));
	}

	int64_t iTimestamp;
	if (TryGetInt(pDict, "timestamp", iTimestamp))
		Embed.set_timestamp((time_t)iTimestamp);

	IDictionaryPtr pFooter;
	if (TryGetDict(pDict, "footer", pFooter))
	{
		std::string Text, IconUrl;
		TryGetString(pFooter, "text", Text);
		TryGetString(pFooter, "iconUrl", IconUrl);
		Embed.set_footer(Text, IconUrl);
	}

	IDictionaryPtr pAuthor;
	if (TryGetDict(pDict, "author", pAuthor))
	{
		std::string Name, Url, IconUrl;
		TryGetString(pAuthor, "name", Name);
		TryGetString(pAuthor, "url", Url);
		TryGetString(pAuthor, "iconUrl", IconUrl);
		Embed.set_author(Name, Url, IconUrl);
	}

	IDictionaryPtr pImage;
	if (TryGetDict(pDict, "image", pImage) && TryGetString(pImage, "url", s))
		Embed.set_image(s);

	IDictionaryPtr pThumbnail;
	if (TryGetDict(pDict, "thumbnail", pThumbnail) && TryGetString(pThumbnail, "url", s))
		Embed.set_thumbnail(s);

	IArrayPtr pFields;
	if (TryGetArray(pDict, "fields", pFields))
	{
		size_t Count = pFields->GetCount();
		for (size_t i = 0; i < Count; i++)
		{
			IArgumentPtr FieldArg;
			GALACTIC_CALL(pFields->GetAt(i, &FieldArg));
			if (!FieldArg->IsDictionary())
				continue;

			IDictionaryPtr pField;
			GALACTIC_CALL(FieldArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pField));

			std::string Name, Value;
			bool bInline = false;
			TryGetString(pField, "name", Name);
			TryGetString(pField, "value", Value);
			TryGetBool(pField, "inline", bInline);

			Embed.add_field(Name, Value, bInline);
		}
	}

	return Embed;
}

static bool BuildComponentFromDict(IDictionaryPtr pDict, dpp::component& Out)
{
	std::string Type;
	TryGetString(pDict, "type", Type);

	if (Type == "select" || Type == "selectmenu" || Type == "select_menu")
	{
		Out.set_type(dpp::cot_selectmenu);

		std::string CustomId, Placeholder;
		if (TryGetString(pDict, "customId", CustomId))
			Out.set_id(CustomId);
		if (TryGetString(pDict, "placeholder", Placeholder))
			Out.set_placeholder(Placeholder);

		int64_t iMin, iMax;
		if (TryGetInt(pDict, "minValues", iMin))
			Out.set_min_values((uint32_t)iMin);
		if (TryGetInt(pDict, "maxValues", iMax))
			Out.set_max_values((uint32_t)iMax);

		bool bDisabled;
		if (TryGetBool(pDict, "disabled", bDisabled))
			Out.set_disabled(bDisabled);

		IArrayPtr pOptions;
		if (TryGetArray(pDict, "options", pOptions))
		{
			size_t Count = pOptions->GetCount();
			for (size_t i = 0; i < Count; i++)
			{
				IArgumentPtr OptArg;
				GALACTIC_CALL(pOptions->GetAt(i, &OptArg));
				if (!OptArg->IsDictionary())
					continue;

				IDictionaryPtr pOpt;
				GALACTIC_CALL(OptArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pOpt));

				std::string Label, Value, Description;
				bool bDefault = false;
				TryGetString(pOpt, "label", Label);
				TryGetString(pOpt, "value", Value);
				TryGetString(pOpt, "description", Description);
				TryGetBool(pOpt, "default", bDefault);

				dpp::select_option Option(Label, Value, Description);
				Option.is_default = bDefault;
				Out.add_select_option(Option);
			}
		}

		return true;
	}

	// Default: button.
	Out.set_type(dpp::cot_button);

	std::string Label;
	if (TryGetString(pDict, "label", Label))
		Out.set_label(Label);

	std::string Style;
	dpp::component_style St = dpp::cos_primary;
	if (TryGetString(pDict, "style", Style))
	{
		if (Style == "secondary" || Style == "grey" || Style == "gray")
			St = dpp::cos_secondary;
		else if (Style == "success" || Style == "green")
			St = dpp::cos_success;
		else if (Style == "danger" || Style == "red")
			St = dpp::cos_danger;
		else if (Style == "link")
			St = dpp::cos_link;
	}

	std::string Url, CustomId;
	if (TryGetString(pDict, "url", Url))
	{
		Out.set_style(dpp::cos_link);
		Out.set_url(Url);
	}
	else
	{
		Out.set_style(St);
		if (TryGetString(pDict, "customId", CustomId))
			Out.set_id(CustomId);
	}

	std::string Emoji;
	if (TryGetString(pDict, "emoji", Emoji))
		Out.set_emoji(Emoji);

	bool bDisabled;
	if (TryGetBool(pDict, "disabled", bDisabled))
		Out.set_disabled(bDisabled);

	return true;
}

// Accepts either a plain string (treated as message content) or a dictionary
// describing a full message (content/embeds/components/ephemeral).
static dpp::message BuildMessageFromArgument(SDK::Argument Arg)
{
	dpp::message Msg;

	Arg.m_pArgument = ResolveJsonArgument(Arg.m_pArgument, true);
	if (Arg.m_pArgument.IsNull())
		return Msg;

	if (Arg.m_pArgument->IsString())
	{
		const char* psz = nullptr;
		size_t Len = 0;
		GALACTIC_CALL(Arg.m_pArgument->ToString(&psz, &Len));
		Msg.set_content(psz != nullptr ? std::string(psz, Len) : std::string());
		return Msg;
	}

	if (!Arg.m_pArgument->IsDictionary())
	{
		SDK::Log(Galactic3D::Interfaces::LogPriority::Warn, "discord: message argument isn't a string or readable object, sending an empty message (pass JSON.stringify(message) for objects)");
		return Msg;
	}

	IDictionaryPtr pDict;
	GALACTIC_CALL(Arg.m_pArgument->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pDict));

	std::string Content;
	if (TryGetString(pDict, "content", Content))
		Msg.set_content(Content);

	bool bEphemeral = false;
	if (TryGetBool(pDict, "ephemeral", bEphemeral) && bEphemeral)
		Msg.set_flags(dpp::m_ephemeral);

	IArrayPtr pEmbeds;
	if (TryGetArray(pDict, "embeds", pEmbeds))
	{
		size_t Count = pEmbeds->GetCount();
		for (size_t i = 0; i < Count; i++)
		{
			IArgumentPtr EmbedArg;
			GALACTIC_CALL(pEmbeds->GetAt(i, &EmbedArg));
			if (!EmbedArg->IsDictionary())
				continue;

			IDictionaryPtr pEmbedDict;
			GALACTIC_CALL(EmbedArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pEmbedDict));

			Msg.add_embed(BuildEmbedFromDict(pEmbedDict));
		}
	}

	IArrayPtr pRows;
	if (TryGetArray(pDict, "components", pRows))
	{
		size_t RowCount = pRows->GetCount();
		for (size_t i = 0; i < RowCount; i++)
		{
			IArgumentPtr RowArg;
			GALACTIC_CALL(pRows->GetAt(i, &RowArg));
			if (!RowArg->IsArray())
				continue;

			IArrayPtr pRow;
			GALACTIC_CALL(RowArg->GetInterface(Galactic3D::Interfaces::ID_Array, (void**)&pRow));

			dpp::component Row;
			Row.set_type(dpp::cot_action_row);

			size_t ColCount = pRow->GetCount();
			for (size_t j = 0; j < ColCount; j++)
			{
				IArgumentPtr CompArg;
				GALACTIC_CALL(pRow->GetAt(j, &CompArg));
				if (!CompArg->IsDictionary())
					continue;

				IDictionaryPtr pCompDict;
				GALACTIC_CALL(CompArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pCompDict));

				dpp::component Child;
				if (BuildComponentFromDict(pCompDict, Child))
					Row.add_component(Child);
			}

			Msg.add_component(Row);
		}
	}

	return Msg;
}

static dpp::command_option_type ParseOptionType(const std::string& s)
{
	if (s == "string") return dpp::co_string;
	if (s == "integer") return dpp::co_integer;
	if (s == "number") return dpp::co_number;
	if (s == "boolean") return dpp::co_boolean;
	if (s == "user") return dpp::co_user;
	if (s == "channel") return dpp::co_channel;
	if (s == "role") return dpp::co_role;
	if (s == "mentionable") return dpp::co_mentionable;
	if (s == "attachment") return dpp::co_attachment;
	if (s == "subcommand") return dpp::co_sub_command;
	if (s == "subcommand_group" || s == "subcommandGroup") return dpp::co_sub_command_group;
	return dpp::co_string;
}

static dpp::command_option BuildCommandOptionFromDict(IDictionaryPtr pDict)
{
	std::string TypeStr, Name, Description;
	TryGetString(pDict, "type", TypeStr);
	TryGetString(pDict, "name", Name);
	TryGetString(pDict, "description", Description);

	bool bRequired = false;
	TryGetBool(pDict, "required", bRequired);

	dpp::command_option Opt(ParseOptionType(TypeStr), Name, Description, bRequired);

	// Suggestions are then supplied at runtime via OnDiscordAutocomplete.
	// Discord rejects an option that has both autocomplete and choices.
	bool bAutocomplete = false;
	if (TryGetBool(pDict, "autocomplete", bAutocomplete) && bAutocomplete)
		Opt.set_auto_complete(true);

	IArrayPtr pChoices;
	if (TryGetArray(pDict, "choices", pChoices))
	{
		size_t Count = pChoices->GetCount();
		for (size_t i = 0; i < Count; i++)
		{
			IArgumentPtr ChoiceArg;
			GALACTIC_CALL(pChoices->GetAt(i, &ChoiceArg));
			if (!ChoiceArg->IsDictionary())
				continue;

			IDictionaryPtr pChoice;
			GALACTIC_CALL(ChoiceArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pChoice));

			std::string ChoiceName;
			TryGetString(pChoice, "name", ChoiceName);

			IArgumentPtr ValueArg;
			if (TryGetDictValue(pChoice, "value", ValueArg))
			{
				if (ValueArg->IsString())
				{
					const char* psz = nullptr;
					size_t Len = 0;
					GALACTIC_CALL(ValueArg->ToString(&psz, &Len));
					Opt.add_choice(dpp::command_option_choice(ChoiceName, std::string(psz != nullptr ? psz : "", Len)));
				}
				else if (ValueArg->IsNumber())
				{
					if (Opt.type == dpp::co_number)
					{
						double d = 0.0;
						GALACTIC_CALL(ValueArg->ToDouble(d));
						Opt.add_choice(dpp::command_option_choice(ChoiceName, d));
					}
					else
					{
						int64_t iv = 0;
						GALACTIC_CALL(ValueArg->ToInt64(iv));
						Opt.add_choice(dpp::command_option_choice(ChoiceName, iv));
					}
				}
			}
		}
	}

	IArrayPtr pSubOptions;
	if (TryGetArray(pDict, "options", pSubOptions))
	{
		size_t Count = pSubOptions->GetCount();
		for (size_t i = 0; i < Count; i++)
		{
			IArgumentPtr SubArg;
			GALACTIC_CALL(pSubOptions->GetAt(i, &SubArg));
			if (!SubArg->IsDictionary())
				continue;

			IDictionaryPtr pSub;
			GALACTIC_CALL(SubArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pSub));

			Opt.add_option(BuildCommandOptionFromDict(pSub));
		}
	}

	return Opt;
}

static dpp::slashcommand BuildSlashCommandFromDict(IDictionaryPtr pDict, dpp::snowflake AppId)
{
	std::string Name, Description;
	TryGetString(pDict, "name", Name);
	TryGetString(pDict, "description", Description);

	dpp::slashcommand Cmd(Name, Description, AppId);

	bool bDmPermission;
	if (TryGetBool(pDict, "dmPermission", bDmPermission))
		Cmd.set_dm_permission(bDmPermission);

	bool bNsfw;
	if (TryGetBool(pDict, "nsfw", bNsfw))
		Cmd.set_nsfw(bNsfw);

	IArrayPtr pOptions;
	if (TryGetArray(pDict, "options", pOptions))
	{
		size_t Count = pOptions->GetCount();
		for (size_t i = 0; i < Count; i++)
		{
			IArgumentPtr OptArg;
			GALACTIC_CALL(pOptions->GetAt(i, &OptArg));
			if (!OptArg->IsDictionary())
				continue;

			IDictionaryPtr pOpt;
			GALACTIC_CALL(OptArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pOpt));

			Cmd.add_option(BuildCommandOptionFromDict(pOpt));
		}
	}

	return Cmd;
}

// Reads the slash command definitions for a bulk registration from argument
// Index: an array of definition objects, or a JSON string of one (see
// ResolveJsonArgument). Fails instead of skipping anything it can't read - a
// bulk registration replaces every existing command, so sending a partial or
// empty list would silently delete the bot's commands.
static bool ReadSlashCommandDefinitions(SDK::State& State, Galactic3D::Interfaces::INativeState* pState, size_t Index, const char* pszFunction, std::vector<dpp::slashcommand>& OutCommands)
{
	IArgumentPtr Arg = ResolveJsonArgument(State.GetArgument(Index).m_pArgument, false);
	if (Arg.IsNull() || !Arg->IsArray())
		return pState->SetError("%s: expected an array of command definitions, or a JSON string of one", pszFunction);

	IArrayPtr pArray;
	GALACTIC_CALL(Arg->GetInterface(Galactic3D::Interfaces::ID_Array, (void**)&pArray));

	size_t Count = pArray->GetCount();
	for (size_t i = 0; i < Count; i++)
	{
		IArgumentPtr CmdArg;
		GALACTIC_CALL(pArray->GetAt(i, &CmdArg));
		if (CmdArg.IsNull() || !CmdArg->IsDictionary())
			return pState->SetError("%s: command definition %d isn't readable as an object (pass JSON.stringify(definitions) instead)", pszFunction, (int)i);

		IDictionaryPtr pCmdDict;
		GALACTIC_CALL(CmdArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pCmdDict));

		OutCommands.push_back(BuildSlashCommandFromDict(pCmdDict, g_pBot->me.id));
	}

	return true;
}

static IDictionaryPtr CheckDictionary(SDK::State& State, size_t Index)
{
	IArgumentPtr Arg = State.GetArgument(Index).m_pArgument;
	if (Arg.IsNull() || !Arg->IsDictionary())
	{
		State.m_pNativeState->SetError("Expected object for argument %d", (int)Index + 1);
		SDK_PROPAGATE_ERROR;
	}

	IDictionaryPtr Dict;
	GALACTIC_CALL(Arg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&Dict));
	return Dict;
}

// -------------------------------------------------------------------------
// Discord -> script event handlers. Registered against the cluster in
// RegisterBotEventHandlers(). Every handler body only copies plain DPP data
// and pushes work onto the main-thread queue - see the threading note above.
// -------------------------------------------------------------------------

static void RegisterBotEventHandlers(dpp::cluster& Bot)
{
	Bot.on_log([](const dpp::log_t& event) {
		dpp::loglevel Severity = event.severity;
		std::string Message = event.message;

		const char* pszLevel = "info";
		switch (Severity)
		{
			case dpp::ll_trace: pszLevel = "trace"; break;
			case dpp::ll_debug: pszLevel = "debug"; break;
			case dpp::ll_warning: pszLevel = "warning"; break;
			case dpp::ll_error: pszLevel = "error"; break;
			case dpp::ll_critical: pszLevel = "critical"; break;
			default: pszLevel = "info"; break;
		}
		std::string Level(pszLevel);

		FireEvent("OnDiscordLog", [Level, Message](SDK::ArrayValue& Args) {
			SDK::StringValue LevelValue(Level.c_str());
			Args.Insert(LevelValue);
			SDK::StringValue MsgValue(Message.c_str());
			Args.Insert(MsgValue);
		});
	});

	Bot.on_ready([](const dpp::ready_t&) {
		QueueMainThread([]() {
			g_bReady = true;
		});

		FireEvent("OnDiscordReady");
	});

	Bot.on_slashcommand([](const dpp::slashcommand_t& event) {
		dpp::interaction_create_t Sliced = event;

		FireEvent("OnDiscordSlashCommand", [Sliced](SDK::ArrayValue& Args) {
			SDK::Argument InteractionValue = MakeInteractionValue(Sliced, "command");
			Args.Insert(InteractionValue);
		});
	});

	// Fired repeatedly while a user types into an option registered with
	// autocomplete: true. Script must answer with interaction.autocomplete()
	// within 3 seconds.
	Bot.on_autocomplete([](const dpp::autocomplete_t& event) {
		dpp::interaction_create_t Sliced = event;

		FireEvent("OnDiscordAutocomplete", [Sliced](SDK::ArrayValue& Args) {
			SDK::Argument InteractionValue = MakeInteractionValue(Sliced, "autocomplete");
			Args.Insert(InteractionValue);
		});
	});

	Bot.on_button_click([](const dpp::button_click_t& event) {
		dpp::interaction_create_t Sliced = event;
		std::string CustomId = event.custom_id;

		FireEvent("OnDiscordButtonClick", [Sliced, CustomId](SDK::ArrayValue& Args) {
			SDK::Argument InteractionValue = MakeInteractionValue(Sliced, "button", CustomId);
			Args.Insert(InteractionValue);
		});
	});

	Bot.on_select_click([](const dpp::select_click_t& event) {
		dpp::interaction_create_t Sliced = event;
		std::string CustomId = event.custom_id;
		std::vector<std::string> Values = event.values;

		FireEvent("OnDiscordSelectMenu", [Sliced, CustomId, Values](SDK::ArrayValue& Args) {
			SDK::Argument InteractionValue = MakeInteractionValue(Sliced, "select", CustomId, Values);
			Args.Insert(InteractionValue);
		});
	});

	Bot.on_message_create([](const dpp::message_create_t& event) {
		dpp::message Msg = event.msg;

		FireEvent("OnDiscordMessage", [Msg](SDK::ArrayValue& Args) {
			SDK::Argument MsgValue = MakeMessageValue(Msg);
			Args.Insert(MsgValue);
		});
	});

	Bot.on_message_delete([](const dpp::message_delete_t& event) {
		std::string MessageId = event.id.str();
		std::string ChannelId = event.channel_id.str();
		std::string GuildId = event.guild_id.str();

		FireEvent("OnDiscordMessageDelete", [MessageId, ChannelId, GuildId](SDK::ArrayValue& Args) {
			SDK::StringValue Id(MessageId.c_str());
			Args.Insert(Id);
			SDK::StringValue Chan(ChannelId.c_str());
			Args.Insert(Chan);
			SDK::StringValue Guild(GuildId.c_str());
			Args.Insert(Guild);
		});
	});

	Bot.on_guild_member_add([](const dpp::guild_member_add_t& event) {
		dpp::guild_member Member = event.added;

		FireEvent("OnDiscordMemberJoin", [Member](SDK::ArrayValue& Args) {
			SDK::Argument MemberValue = MakeMemberValue(Member);
			Args.Insert(MemberValue);
		});
	});

	Bot.on_guild_member_remove([](const dpp::guild_member_remove_t& event) {
		dpp::user User = event.removed;
		std::string GuildId = event.guild_id.str();

		FireEvent("OnDiscordMemberLeave", [User, GuildId](SDK::ArrayValue& Args) {
			SDK::Argument UserValue = MakeUserValue(User);
			Args.Insert(UserValue);
			SDK::StringValue Guild(GuildId.c_str());
			Args.Insert(Guild);
		});
	});

	Bot.on_guild_member_update([](const dpp::guild_member_update_t& event) {
		dpp::guild_member Member = event.updated;

		FireEvent("OnDiscordMemberUpdate", [Member](SDK::ArrayValue& Args) {
			SDK::Argument MemberValue = MakeMemberValue(Member);
			Args.Insert(MemberValue);
		});
	});

	Bot.on_guild_role_create([](const dpp::guild_role_create_t& event) {
		dpp::role Role = event.created;

		FireEvent("OnDiscordRoleCreate", [Role](SDK::ArrayValue& Args) {
			SDK::Argument RoleValue = MakeRoleValue(Role);
			Args.Insert(RoleValue);
		});
	});

	Bot.on_guild_role_delete([](const dpp::guild_role_delete_t& event) {
		std::string RoleId = event.role_id.str();
		std::string GuildId = event.deleting_guild.id.str();

		FireEvent("OnDiscordRoleDelete", [RoleId, GuildId](SDK::ArrayValue& Args) {
			SDK::StringValue Id(RoleId.c_str());
			Args.Insert(Id);
			SDK::StringValue Guild(GuildId.c_str());
			Args.Insert(Guild);
		});
	});

	Bot.on_guild_ban_add([](const dpp::guild_ban_add_t& event) {
		dpp::user User = event.banned;
		std::string GuildId = event.banning_guild.id.str();

		FireEvent("OnDiscordBanAdd", [User, GuildId](SDK::ArrayValue& Args) {
			SDK::Argument UserValue = MakeUserValue(User);
			Args.Insert(UserValue);
			SDK::StringValue Guild(GuildId.c_str());
			Args.Insert(Guild);
		});
	});

	Bot.on_guild_ban_remove([](const dpp::guild_ban_remove_t& event) {
		dpp::user User = event.unbanned;
		std::string GuildId = event.unbanning_guild.id.str();

		FireEvent("OnDiscordBanRemove", [User, GuildId](SDK::ArrayValue& Args) {
			SDK::Argument UserValue = MakeUserValue(User);
			Args.Insert(UserValue);
			SDK::StringValue Guild(GuildId.c_str());
			Args.Insert(Guild);
		});
	});

	// Member joined a voice channel.
	Bot.on_voice_state_update([](const dpp::voice_state_update_t& event) {
		if (event.state.channel_id == 0)
			return;

		std::string UserId = event.state.user_id.str();
		std::string ChannelId = event.state.channel_id.str();
		std::string GuildId = event.state.guild_id.str();

		FireEvent("OnDiscordMemberJoinVoice", [UserId, ChannelId, GuildId](SDK::ArrayValue& Args) {
			SDK::StringValue User(UserId.c_str());
			Args.Insert(User);
			SDK::StringValue Chan(ChannelId.c_str());
			Args.Insert(Chan);
			SDK::StringValue Guild(GuildId.c_str());
			Args.Insert(Guild);
		});
	});

	// Voice state updates only cover changes, so anyone already in voice when the
	// bot connects (or a guild becomes available) would otherwise go unseen.
	// GUILD_CREATE carries the guild's current voice states: report each one as
	// a join, so scripts see the same events as for a live join.
	Bot.on_guild_create([](const dpp::guild_create_t& event) {
		std::string GuildId = event.created.id.str();

		for (const auto& Entry : event.created.voice_members)
		{
			const dpp::voicestate& State = Entry.second;
			if (State.channel_id == 0)
				continue;

			std::string UserId = State.user_id.str();
			std::string ChannelId = State.channel_id.str();

			FireEvent("OnDiscordMemberJoinVoice", [UserId, ChannelId, GuildId](SDK::ArrayValue& Args) {
				SDK::StringValue User(UserId.c_str());
				Args.Insert(User);
				SDK::StringValue Chan(ChannelId.c_str());
				Args.Insert(Chan);
				SDK::StringValue Guild(GuildId.c_str());
				Args.Insert(Guild);
			});
		}
	});

	// Member left a voice channel.
	Bot.on_voice_state_update([](const dpp::voice_state_update_t& event) {
		if (event.state.channel_id != 0)
			return;

		std::string UserId = event.state.user_id.str();
		std::string GuildId = event.state.guild_id.str();

		FireEvent("OnDiscordMemberLeaveVoice", [UserId, GuildId](SDK::ArrayValue& Args) {
			SDK::StringValue User(UserId.c_str());
			Args.Insert(User);
			SDK::NullValue Chan;
			Args.Insert(Chan);
			SDK::StringValue Guild(GuildId.c_str());
			Args.Insert(Guild);
		});
	});
}

// -------------------------------------------------------------------------
// ModuleRegister
// -------------------------------------------------------------------------

void ModuleRegister()
{
	g_ConnectionClass = SDK::Class("DiscordConnection");
	g_UserClass = SDK::Class("DiscordUser");
	g_GuildClass = SDK::Class("DiscordGuild");
	g_GuildMemberClass = SDK::Class("DiscordGuildMember");
	g_ChannelClass = SDK::Class("DiscordChannel");
	g_RoleClass = SDK::Class("DiscordRole");
	g_MessageClass = SDK::Class("DiscordMessage");
	g_InteractionClass = SDK::Class("DiscordInteraction");

	// --- discord.* namespace functions -----------------------------------

	SDK::RegisterFunction("init", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);

		if (g_pBot != nullptr)
			return pState->SetError("discord.init: a connection is already active, call close() first");

		if (g_TriggerEventFunction.IsNull())
			return pState->SetError("discord.init: call module.discord.getTriggerEvent(triggerEvent) before init()");

		const char* szToken = State.CheckString(0);

		uint32_t Intents = dpp::i_default_intents | dpp::i_guild_members | dpp::i_message_content | dpp::i_guild_voice_states | dpp::i_guild_messages | dpp::i_guild_message_reactions;
		if (argc > 1)
		{
			int64_t CustomIntents;
			State.CheckNumber(1, CustomIntents);
			Intents = (uint32_t)CustomIntents;
		}

		g_pBot = std::make_unique<dpp::cluster>(szToken, Intents);
		g_bReady = false;

		RegisterBotEventHandlers(*g_pBot);

		// Non-blocking: spawns the shard/gateway threads and returns immediately.
		g_pBot->start(dpp::st_return);

		SDK::ClassValue<CDiscordConnection, g_ConnectionClass> Connection(new CDiscordConnection());
		State.Return(Connection);
		return true;

		SDK_ENDTRY;
	});

	// setNextCallback(callback) - the callback for the next discord.* method call (see g_NextCallback)
	SDK::RegisterFunction("setNextCallback", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		g_NextCallback = State.CheckFunction(0);

		return true;

		SDK_ENDTRY;
	});

	// clearNextCallback() - drops a pending callback that no method call used
	SDK::RegisterFunction("clearNextCallback", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		g_NextCallback = IFunctionPtr();
		return true;
	});

	SDK::RegisterFunction("getTriggerEvent", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);

		Galactic3D::Strong<Galactic3D::Interfaces::IFunction> pFunction;
		GALACTIC_CALL(State.m_pNativeState->CheckFunction(0, &pFunction));

		g_TriggerEventFunction = pFunction;

		return true;

		SDK_ENDTRY;
	});

	// Drains the thread-safe event/callback queue on the calling (script)
	// thread. MUST be called once per server tick - this is what actually
	// fires OnDiscord* events and REST completion callbacks.
	SDK::RegisterFunction("poll", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		std::deque<std::function<void()>> Batch;
		{
			std::lock_guard<std::mutex> Lock(g_QueueMutex);
			std::swap(Batch, g_EventQueue);
		}

		for (auto& Fn : Batch)
		{
			try
			{
				Fn();
			}
			catch (GException& e)
			{
				SDK::Log(Galactic3D::Interfaces::LogPriority::Error, e.what());
			}
			catch (std::exception& e)
			{
				SDK::Log(Galactic3D::Interfaces::LogPriority::Error, e.what());
			}
			catch (std::nullptr_t)
			{
				// A script callback set an error via SetError(). It isn't printed anywhere else, so log it here
				SDK::Log(Galactic3D::Interfaces::LogPriority::Error, "discord.poll: a script callback/event handler threw an error while being dispatched");
			}
			catch (...)
			{
				SDK::Log(Galactic3D::Interfaces::LogPriority::Error, "discord.poll: unknown exception while dispatching a queued event");
			}
		}

		return true;

		SDK_ENDTRY;
	});

	SDK::RegisterFunction("close", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		g_pBot.reset();
		g_bReady = false;

		std::lock_guard<std::mutex> Lock(g_QueueMutex);
		g_EventQueue.clear();

		return true;

		SDK_ENDTRY;
	});

	SDK::AddProperty("ready", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		SDK::BooleanValue Value(g_bReady && g_pBot != nullptr);
		State.Return(Value);
		return true;

		SDK_ENDTRY;
	});

	SDK::AddProperty("botId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		SDK::StringValue Value(g_pBot != nullptr ? g_pBot->me.id.str().c_str() : "");
		State.Return(Value);
		return true;

		SDK_ENDTRY;
	});

	SDK::AddProperty("botUsername", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		SDK::StringValue Value(g_pBot != nullptr ? g_pBot->me.username.c_str() : "");
		State.Return(Value);
		return true;

		SDK_ENDTRY;
	});

	// --- intent flags, for discord.init(token, intents) -------------------

	SDK::Define("DISCORD_INTENT_GUILDS", (uint32_t)dpp::i_guilds);
	SDK::Define("DISCORD_INTENT_GUILD_MEMBERS", (uint32_t)dpp::i_guild_members);
	SDK::Define("DISCORD_INTENT_GUILD_BANS", (uint32_t)dpp::i_guild_bans);
	SDK::Define("DISCORD_INTENT_GUILD_VOICE_STATES", (uint32_t)dpp::i_guild_voice_states);
	SDK::Define("DISCORD_INTENT_GUILD_PRESENCES", (uint32_t)dpp::i_guild_presences);
	SDK::Define("DISCORD_INTENT_GUILD_MESSAGES", (uint32_t)dpp::i_guild_messages);
	SDK::Define("DISCORD_INTENT_GUILD_MESSAGE_REACTIONS", (uint32_t)dpp::i_guild_message_reactions);
	SDK::Define("DISCORD_INTENT_DIRECT_MESSAGES", (uint32_t)dpp::i_direct_messages);
	SDK::Define("DISCORD_INTENT_MESSAGE_CONTENT", (uint32_t)dpp::i_message_content);
	SDK::Define("DISCORD_INTENT_DEFAULT", (uint32_t)dpp::i_default_intents);
	SDK::Define("DISCORD_INTENT_ALL", (uint32_t)dpp::i_all_intents);

	// --- presence, for connection.setPresence(text, activityType, status) ---

	SDK::Define("DISCORD_ACTIVITY_PLAYING", (uint32_t)dpp::at_game);
	SDK::Define("DISCORD_ACTIVITY_STREAMING", (uint32_t)dpp::at_streaming);
	SDK::Define("DISCORD_ACTIVITY_LISTENING", (uint32_t)dpp::at_listening);
	SDK::Define("DISCORD_ACTIVITY_WATCHING", (uint32_t)dpp::at_watching);
	SDK::Define("DISCORD_ACTIVITY_CUSTOM", (uint32_t)dpp::at_custom);
	SDK::Define("DISCORD_ACTIVITY_COMPETING", (uint32_t)dpp::at_competing);

	SDK::Define("DISCORD_STATUS_ONLINE", (uint32_t)dpp::ps_online);
	SDK::Define("DISCORD_STATUS_IDLE", (uint32_t)dpp::ps_idle);
	SDK::Define("DISCORD_STATUS_DND", (uint32_t)dpp::ps_dnd);
	SDK::Define("DISCORD_STATUS_INVISIBLE", (uint32_t)dpp::ps_invisible);

	// --- DiscordConnection --------------------------------------------------

	g_ConnectionClass.RegisterFunction("sendMessage", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);
		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(1));
		Msg.channel_id = ChannelId;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->message_create(Msg, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeMessageValue(cc.get<dpp::message>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("editMessage", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);
		dpp::snowflake MessageId = CheckSnowflake(State, 1);
		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(2));
		Msg.id = MessageId;
		Msg.channel_id = ChannelId;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 3);
		g_pBot->message_edit(Msg, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeMessageValue(cc.get<dpp::message>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("deleteMessage", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);
		dpp::snowflake MessageId = CheckSnowflake(State, 1);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->message_delete(MessageId, ChannelId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("getMessage", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);
		dpp::snowflake MessageId = CheckSnowflake(State, 1);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->message_get(MessageId, ChannelId, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeMessageValue(cc.get<dpp::message>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("addReaction", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);
		dpp::snowflake MessageId = CheckSnowflake(State, 1);
		const char* szEmoji = State.CheckString(2);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 3);
		g_pBot->message_add_reaction(MessageId, ChannelId, szEmoji, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("removeReaction", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);
		dpp::snowflake MessageId = CheckSnowflake(State, 1);
		const char* szEmoji = State.CheckString(2);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 3);
		g_pBot->message_delete_own_reaction(MessageId, ChannelId, szEmoji, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("removeAllReactions", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);
		dpp::snowflake MessageId = CheckSnowflake(State, 1);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->message_delete_all_reactions(MessageId, ChannelId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("sendDirectMessage", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(1));

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->direct_message_create(UserId, Msg, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeMessageValue(cc.get<dpp::message>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("getGuild", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake GuildId = CheckSnowflake(State, 0);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_get(GuildId, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeGuildValue(cc.get<dpp::guild>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("getChannel", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->channel_get(ChannelId, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeChannelValue(cc.get<dpp::channel>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("getUser", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->user_get(UserId, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeUserValue(cc.get<dpp::user>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("registerGlobalCommand", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr || !g_bReady)
			return pState->SetError("discord: not connected/ready, call init() and wait for OnDiscordReady first");

		IDictionaryPtr pDict = CheckDictionary(State, 0);
		dpp::slashcommand Cmd = BuildSlashCommandFromDict(pDict, g_pBot->me.id);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->global_command_create(Cmd, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			dpp::slashcommand Created = cc.get<dpp::slashcommand>();
			SDK::StringValue Id(Created.id.str().c_str());
			Args.Insert(Id);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("bulkRegisterGlobalCommands", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr || !g_bReady)
			return pState->SetError("discord: not connected/ready, call init() and wait for OnDiscordReady first");

		std::vector<dpp::slashcommand> Commands;
		if (!ReadSlashCommandDefinitions(State, pState, 0, "bulkRegisterGlobalCommands", Commands))
			return false;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->global_bulk_command_create(Commands, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("deleteGlobalCommand", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake CommandId = CheckSnowflake(State, 0);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->global_command_delete(CommandId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	// setPresence(text, [activityType = DISCORD_ACTIVITY_PLAYING], [status = DISCORD_STATUS_ONLINE])
	// Sets the bot's status/activity (e.g. "Playing 10/120 players") on every shard. Returns false
	// (and does nothing) until the bot is ready, so call it again from OnDiscordReady.
	g_ConnectionClass.RegisterFunction("setPresence", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		const char* szText = State.CheckString(0);

		int64_t ActivityType = dpp::at_game;
		if (argc > 1)
			State.CheckNumber(1, ActivityType);

		int64_t Status = dpp::ps_online;
		if (argc > 2)
			State.CheckNumber(2, Status);

		if (!g_bReady)
		{
			SDK::BooleanValue Value(false);
			State.Return(Value);
			return true;
		}

		g_pBot->set_presence(dpp::presence((dpp::presence_status)Status, (dpp::activity_type)ActivityType, szText));

		SDK::BooleanValue Value(true);
		State.Return(Value);
		return true;

		SDK_ENDTRY;
	});

	g_ConnectionClass.RegisterFunction("close", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordConnection, g_ConnectionClass>();

		g_pBot.reset();
		g_bReady = false;

		std::lock_guard<std::mutex> Lock(g_QueueMutex);
		g_EventQueue.clear();

		return true;

		SDK_ENDTRY;
	});

	// --- DiscordGuild ---------------------------------------------------

	g_GuildClass.AddProperty("id", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		SDK::StringValue Value(pThis->m_Guild.id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildClass.AddProperty("name", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		SDK::StringValue Value(pThis->m_Guild.name.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildClass.AddProperty("ownerId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		SDK::StringValue Value(pThis->m_Guild.owner_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildClass.AddProperty("memberCount", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		SDK::NumberValue Value((uint32_t)pThis->m_Guild.member_count);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildClass.AddProperty("iconUrl", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		SDK::StringValue Value(pThis->m_Guild.get_icon_url().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("getMember", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		dpp::snowflake GuildId = pThis->m_Guild.id;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_get_member(GuildId, UserId, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeMemberValue(cc.get<dpp::guild_member>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	// Discord has no "fetch a single role" REST call - roles only ever come
	// from the guild's own payload/cache, so this is a synchronous cache
	// lookup rather than a REST round trip. Returns null if not cached.
	g_GuildClass.RegisterFunction("getRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		State.CheckThis<CDiscordGuild, g_GuildClass>();

		dpp::snowflake RoleId = CheckSnowflake(State, 0);
		dpp::role* pRole = dpp::find_role(RoleId);
		if (pRole == nullptr)
		{
			SDK::NullValue Value;
			State.Return(Value);
		}
		else
		{
			SDK::Argument Value = MakeRoleValue(*pRole);
			State.Return(Value);
		}

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("getRoles", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake GuildId = pThis->m_Guild.id;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 0);
		g_pBot->roles_get(GuildId, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			dpp::role_map Roles = cc.get<dpp::role_map>();
			SDK::ArrayValue RoleArray;
			for (auto& Entry : Roles)
			{
				SDK::Argument RoleValue = MakeRoleValue(Entry.second);
				RoleArray.Insert(RoleValue);
			}
			Args.Insert(RoleArray);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("kickMember", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_member_kick(pThis->m_Guild.id, UserId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("banMember", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);

		uint32_t DeleteMessageSeconds = 0;
		size_t CallbackIndex = 1;
		if (argc > 1)
		{
			IArgumentPtr Arg1 = State.GetArgument(1).m_pArgument;
			if (!Arg1.IsNull() && Arg1->IsNumber())
			{
				int64_t Seconds = 0;
				Arg1->ToInt64(Seconds);
				DeleteMessageSeconds = (uint32_t)Seconds;
				CallbackIndex = 2;
			}
		}

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, CallbackIndex);
		g_pBot->guild_ban_add(pThis->m_Guild.id, UserId, DeleteMessageSeconds, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("unbanMember", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_ban_delete(pThis->m_Guild.id, UserId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("timeoutMember", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		int64_t Seconds;
		State.CheckNumber(1, Seconds);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->guild_member_timeout(pThis->m_Guild.id, UserId, (time_t)(time(nullptr) + Seconds), MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("removeTimeout", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_member_timeout_remove(pThis->m_Guild.id, UserId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("setNickname", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		const char* szNickname = State.CheckString(1);

		dpp::guild_member Gm;
		Gm.guild_id = pThis->m_Guild.id;
		Gm.user_id = UserId;
		Gm.set_nickname(szNickname);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->guild_edit_member(Gm, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("addRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		dpp::snowflake RoleId = CheckSnowflake(State, 1);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->guild_member_add_role(pThis->m_Guild.id, UserId, RoleId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("removeRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		dpp::snowflake RoleId = CheckSnowflake(State, 1);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->guild_member_remove_role(pThis->m_Guild.id, UserId, RoleId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("setMemberMute", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		bool bMute;
		State.CheckBoolean(1, bMute);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		EditMemberVoiceFlag(pThis->m_Guild.id, UserId, "mute", bMute, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("setMemberDeaf", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		bool bDeaf;
		State.CheckBoolean(1, bDeaf);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		EditMemberVoiceFlag(pThis->m_Guild.id, UserId, "deaf", bDeaf, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("moveMemberVoiceChannel", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake UserId = CheckSnowflake(State, 0);
		dpp::snowflake ChannelId = CheckSnowflake(State, 1); // pass "0" to disconnect

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->guild_member_move(ChannelId, pThis->m_Guild.id, UserId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("createRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		IDictionaryPtr pDict = CheckDictionary(State, 0);

		dpp::role Role;
		Role.guild_id = pThis->m_Guild.id;

		std::string Name;
		if (TryGetString(pDict, "name", Name))
			Role.name = Name;

		int64_t iColor;
		if (TryGetInt(pDict, "color", iColor))
			Role.colour = (uint32_t)iColor;

		uint8_t Flags = 0;
		bool bHoist;
		if (TryGetBool(pDict, "hoist", bHoist) && bHoist)
			Flags |= dpp::r_hoist;

		bool bMentionable;
		if (TryGetBool(pDict, "mentionable", bMentionable) && bMentionable)
			Flags |= dpp::r_mentionable;

		Role.set_flags(Flags);

		int64_t iPermissions;
		if (TryGetInt(pDict, "permissions", iPermissions))
			Role.permissions = (uint64_t)iPermissions;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->role_create(Role, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeRoleValue(cc.get<dpp::role>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("editRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake RoleId = CheckSnowflake(State, 0);
		IDictionaryPtr pDict = CheckDictionary(State, 1);

		dpp::role* pCached = dpp::find_role(RoleId);
		dpp::role Role = pCached != nullptr ? *pCached : dpp::role();
		Role.id = RoleId;
		Role.guild_id = pThis->m_Guild.id;

		std::string Name;
		if (TryGetString(pDict, "name", Name))
			Role.name = Name;

		int64_t iColor;
		if (TryGetInt(pDict, "color", iColor))
			Role.colour = (uint32_t)iColor;

		uint8_t Flags = Role.flags;
		bool bHoist;
		if (TryGetBool(pDict, "hoist", bHoist))
		{
			if (bHoist) Flags |= dpp::r_hoist; else Flags &= ~dpp::r_hoist;
		}

		bool bMentionable;
		if (TryGetBool(pDict, "mentionable", bMentionable))
		{
			if (bMentionable) Flags |= dpp::r_mentionable; else Flags &= ~dpp::r_mentionable;
		}

		Role.set_flags(Flags);

		int64_t iPermissions;
		if (TryGetInt(pDict, "permissions", iPermissions))
			Role.permissions = (uint64_t)iPermissions;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 2);
		g_pBot->role_edit(Role, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeRoleValue(cc.get<dpp::role>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("deleteRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake RoleId = CheckSnowflake(State, 0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->role_delete(pThis->m_Guild.id, RoleId, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("registerCommand", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr || !g_bReady)
			return pState->SetError("discord: not connected/ready, call init() and wait for OnDiscordReady first");

		IDictionaryPtr pDict = CheckDictionary(State, 0);
		dpp::slashcommand Cmd = BuildSlashCommandFromDict(pDict, g_pBot->me.id);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_command_create(Cmd, pThis->m_Guild.id, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			dpp::slashcommand Created = cc.get<dpp::slashcommand>();
			SDK::StringValue Id(Created.id.str().c_str());
			Args.Insert(Id);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("bulkRegisterCommands", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr || !g_bReady)
			return pState->SetError("discord: not connected/ready, call init() and wait for OnDiscordReady first");

		std::vector<dpp::slashcommand> Commands;
		if (!ReadSlashCommandDefinitions(State, pState, 0, "bulkRegisterCommands", Commands))
			return false;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_bulk_command_create(Commands, pThis->m_Guild.id, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_GuildClass.RegisterFunction("deleteCommand", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuild, g_GuildClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake CommandId = CheckSnowflake(State, 0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_command_delete(CommandId, pThis->m_Guild.id, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	// --- DiscordGuildMember -----------------------------------------------

	g_GuildMemberClass.AddProperty("id", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		SDK::StringValue Value(pThis->m_Member.user_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.AddProperty("guildId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		SDK::StringValue Value(pThis->m_Member.guild_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.AddProperty("nickname", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		SDK::StringValue Value(pThis->m_Member.get_nickname().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.AddProperty("roles", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();

		SDK::ArrayValue Roles;
		for (auto& RoleId : pThis->m_Member.get_roles())
		{
			SDK::StringValue Value(RoleId.str().c_str());
			Roles.Insert(Value);
		}
		State.Return(Roles);
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.AddProperty("communicationDisabledUntil", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		SDK::NumberValue Value((int64_t)pThis->m_Member.communication_disabled_until);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.AddProperty("user", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();

		dpp::user* pUserCached = dpp::find_user(pThis->m_Member.user_id);
		if (pUserCached != nullptr)
		{
			SDK::Argument Value = MakeUserValue(*pUserCached);
			State.Return(Value);
		}
		else
		{
			dpp::user Minimal;
			Minimal.id = pThis->m_Member.user_id;
			SDK::Argument Value = MakeUserValue(Minimal);
			State.Return(Value);
		}

		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("kick", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 0);
		g_pBot->guild_member_kick(pThis->m_Member.guild_id, pThis->m_Member.user_id, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("ban", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		uint32_t DeleteMessageSeconds = 0;
		size_t CallbackIndex = 0;
		if (argc > 0)
		{
			IArgumentPtr Arg0 = State.GetArgument(0).m_pArgument;
			if (!Arg0.IsNull() && Arg0->IsNumber())
			{
				int64_t Seconds = 0;
				Arg0->ToInt64(Seconds);
				DeleteMessageSeconds = (uint32_t)Seconds;
				CallbackIndex = 1;
			}
		}

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, CallbackIndex);
		g_pBot->guild_ban_add(pThis->m_Member.guild_id, pThis->m_Member.user_id, DeleteMessageSeconds, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("timeout", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		int64_t Seconds;
		State.CheckNumber(0, Seconds);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_member_timeout(pThis->m_Member.guild_id, pThis->m_Member.user_id, (time_t)(time(nullptr) + Seconds), MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("removeTimeout", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 0);
		g_pBot->guild_member_timeout_remove(pThis->m_Member.guild_id, pThis->m_Member.user_id, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("setNickname", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		const char* szNickname = State.CheckString(0);

		dpp::guild_member Gm;
		Gm.guild_id = pThis->m_Member.guild_id;
		Gm.user_id = pThis->m_Member.user_id;
		Gm.set_nickname(szNickname);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_edit_member(Gm, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("addRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake RoleId = CheckSnowflake(State, 0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_member_add_role(pThis->m_Member.guild_id, pThis->m_Member.user_id, RoleId, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("removeRole", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake RoleId = CheckSnowflake(State, 0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_member_remove_role(pThis->m_Member.guild_id, pThis->m_Member.user_id, RoleId, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("setMute", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		bool bMute;
		State.CheckBoolean(0, bMute);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		EditMemberVoiceFlag(pThis->m_Member.guild_id, pThis->m_Member.user_id, "mute", bMute, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("setDeaf", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		bool bDeaf;
		State.CheckBoolean(0, bDeaf);

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		EditMemberVoiceFlag(pThis->m_Member.guild_id, pThis->m_Member.user_id, "deaf", bDeaf, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	g_GuildMemberClass.RegisterFunction("moveVoiceChannel", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordGuildMember, g_GuildMemberClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::snowflake ChannelId = CheckSnowflake(State, 0); // pass "0" to disconnect
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->guild_member_move(ChannelId, pThis->m_Member.guild_id, pThis->m_Member.user_id, MakeCompletion(pCallback));
		return true;
		SDK_ENDTRY;
	});

	// --- DiscordChannel -----------------------------------------------------

	g_ChannelClass.AddProperty("id", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordChannel, g_ChannelClass>();
		SDK::StringValue Value(pThis->m_Channel.id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_ChannelClass.AddProperty("name", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordChannel, g_ChannelClass>();
		SDK::StringValue Value(pThis->m_Channel.name.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_ChannelClass.AddProperty("guildId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordChannel, g_ChannelClass>();
		SDK::StringValue Value(pThis->m_Channel.guild_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_ChannelClass.AddProperty("type", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordChannel, g_ChannelClass>();

		const char* pszType = "unknown";
		switch (pThis->m_Channel.get_type())
		{
			case dpp::CHANNEL_TEXT: pszType = "text"; break;
			case dpp::DM: pszType = "dm"; break;
			case dpp::CHANNEL_VOICE: pszType = "voice"; break;
			case dpp::GROUP_DM: pszType = "group_dm"; break;
			case dpp::CHANNEL_CATEGORY: pszType = "category"; break;
			case dpp::CHANNEL_ANNOUNCEMENT: pszType = "announcement"; break;
			case dpp::CHANNEL_ANNOUNCEMENT_THREAD: pszType = "announcement_thread"; break;
			case dpp::CHANNEL_PUBLIC_THREAD: pszType = "public_thread"; break;
			case dpp::CHANNEL_PRIVATE_THREAD: pszType = "private_thread"; break;
			case dpp::CHANNEL_STAGE: pszType = "stage"; break;
			case dpp::CHANNEL_FORUM: pszType = "forum"; break;
			default: break;
		}

		SDK::StringValue Value(pszType);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_ChannelClass.AddProperty("topic", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordChannel, g_ChannelClass>();
		SDK::StringValue Value(pThis->m_Channel.topic.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_ChannelClass.RegisterFunction("sendMessage", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordChannel, g_ChannelClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(0));
		Msg.channel_id = pThis->m_Channel.id;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->message_create(Msg, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeMessageValue(cc.get<dpp::message>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	// --- DiscordRole ----------------------------------------------------

	g_RoleClass.AddProperty("id", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		SDK::StringValue Value(pThis->m_Role.id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_RoleClass.AddProperty("name", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		SDK::StringValue Value(pThis->m_Role.name.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_RoleClass.AddProperty("color", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		SDK::NumberValue Value((uint32_t)pThis->m_Role.colour);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_RoleClass.AddProperty("position", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		SDK::NumberValue Value((uint32_t)pThis->m_Role.position);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_RoleClass.AddProperty("guildId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		SDK::StringValue Value(pThis->m_Role.guild_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_RoleClass.AddProperty("mentionable", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		SDK::BooleanValue Value(pThis->m_Role.is_mentionable());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_RoleClass.AddProperty("hoisted", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		SDK::BooleanValue Value(pThis->m_Role.is_hoisted());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_RoleClass.AddProperty("permissions", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordRole, g_RoleClass>();
		char szBuf[32];
		snprintf(szBuf, sizeof(szBuf), "%llu", (unsigned long long)(uint64_t)pThis->m_Role.permissions);
		SDK::StringValue Value(szBuf);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	// --- DiscordUser ------------------------------------------------------

	g_UserClass.AddProperty("id", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordUser, g_UserClass>();
		SDK::StringValue Value(pThis->m_User.id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_UserClass.AddProperty("username", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordUser, g_UserClass>();
		SDK::StringValue Value(pThis->m_User.username.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_UserClass.AddProperty("globalName", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordUser, g_UserClass>();
		SDK::StringValue Value(pThis->m_User.global_name.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_UserClass.AddProperty("avatarUrl", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordUser, g_UserClass>();
		SDK::StringValue Value(pThis->m_User.get_avatar_url().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_UserClass.AddProperty("isBot", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordUser, g_UserClass>();
		SDK::BooleanValue Value(pThis->m_User.is_bot());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_UserClass.AddProperty("mention", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordUser, g_UserClass>();
		SDK::StringValue Value(pThis->m_User.get_mention().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	// --- DiscordMessage -----------------------------------------------------

	g_MessageClass.AddProperty("id", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		SDK::StringValue Value(pThis->m_Message.id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_MessageClass.AddProperty("content", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		SDK::StringValue Value(pThis->m_Message.content.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_MessageClass.AddProperty("channelId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		SDK::StringValue Value(pThis->m_Message.channel_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_MessageClass.AddProperty("guildId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		SDK::StringValue Value(pThis->m_Message.guild_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_MessageClass.AddProperty("author", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		SDK::Argument Value = MakeUserValue(pThis->m_Message.author);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_MessageClass.RegisterFunction("edit", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(0));
		Msg.id = pThis->m_Message.id;
		Msg.channel_id = pThis->m_Message.channel_id;

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->message_edit(Msg, MakeCompletion(pCallback, [](SDK::ArrayValue& Args, const dpp::confirmation_callback_t& cc) {
			SDK::Argument ResultValue = MakeMessageValue(cc.get<dpp::message>());
			Args.Insert(ResultValue);
		}));

		return true;

		SDK_ENDTRY;
	});

	g_MessageClass.RegisterFunction("delete", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 0);
		g_pBot->message_delete(pThis->m_Message.id, pThis->m_Message.channel_id, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_MessageClass.RegisterFunction("addReaction", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordMessage, g_MessageClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		const char* szEmoji = State.CheckString(0);
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		g_pBot->message_add_reaction(pThis->m_Message.id, pThis->m_Message.channel_id, szEmoji, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	// --- DiscordInteraction -------------------------------------------------

	g_InteractionClass.AddProperty("type", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		SDK::StringValue Value(pThis->m_Kind.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("commandName", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		const dpp::command_interaction* pCommand = GetCommandInteraction(pThis->m_Event.command);
		SDK::StringValue Value(pCommand != nullptr ? pCommand->name.c_str() : "");
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("customId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		SDK::StringValue Value(pThis->m_CustomId.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("values", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		SDK::ArrayValue Values;
		for (auto& s : pThis->m_Values)
		{
			SDK::StringValue Value(s.c_str());
			Values.Insert(Value);
		}
		State.Return(Values);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("guildId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		SDK::StringValue Value(pThis->m_Event.command.guild_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("channelId", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		SDK::StringValue Value(pThis->m_Event.command.channel_id.str().c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("locale", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		SDK::StringValue Value(pThis->m_Event.command.locale.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("user", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		SDK::Argument Value = MakeUserValue(pThis->m_Event.command.usr);
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("member", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		if (pThis->m_Event.command.guild_id == 0)
		{
			SDK::NullValue Value;
			State.Return(Value);
		}
		else
		{
			SDK::Argument Value = MakeMemberValue(pThis->m_Event.command.member);
			State.Return(Value);
		}

		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("options", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		SDK::DictionaryValue Options;
		if (const dpp::command_interaction* pCommand = GetCommandInteraction(pThis->m_Event.command))
		{
			std::string Sub, SubGroup;
			FlattenCommandOptions(pThis->m_Event.command, pCommand->options, Options, &Sub, &SubGroup);
		}

		State.Return(Options);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.AddProperty("subcommand", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		std::string Sub, SubGroup;
		if (const dpp::command_interaction* pCommand = GetCommandInteraction(pThis->m_Event.command))
		{
			SDK::DictionaryValue Scratch;
			FlattenCommandOptions(pThis->m_Event.command, pCommand->options, Scratch, &Sub, &SubGroup);
		}

		SDK::StringValue Value(Sub.c_str());
		State.Return(Value);
		return true;
		SDK_ENDTRY;
	});

	// { name, value } of the option being typed into, for "autocomplete"
	// interactions - null otherwise. value is always the raw text typed so far.
	g_InteractionClass.AddProperty("focusedOption", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;
		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		const dpp::command_interaction* pCommand = GetCommandInteraction(pThis->m_Event.command);
		const dpp::command_data_option* pFocused = (pCommand != nullptr) ? FindFocusedOption(pCommand->options) : nullptr;
		if (pFocused == nullptr)
		{
			SDK::NullValue Value;
			State.Return(Value);
			return true;
		}

		std::string Text;
		if (std::holds_alternative<std::string>(pFocused->value))
			Text = std::get<std::string>(pFocused->value);
		else if (std::holds_alternative<int64_t>(pFocused->value))
			Text = std::to_string(std::get<int64_t>(pFocused->value));
		else if (std::holds_alternative<double>(pFocused->value))
			Text = std::to_string(std::get<double>(pFocused->value));

		SDK::DictionaryValue Focused;
		SDK::StringValue Name(pFocused->name.c_str());
		Focused.Set("name", Name);
		SDK::StringValue Value(Text.c_str());
		Focused.Set("value", Value);
		State.Return(Focused);
		return true;
		SDK_ENDTRY;
	});

	g_InteractionClass.RegisterFunction("reply", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(0));
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);

		if (pCallback.IsNull())
			pThis->m_Event.reply(Msg);
		else
			pThis->m_Event.reply(dpp::ir_channel_message_with_source, Msg, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_InteractionClass.RegisterFunction("deferReply", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		bool bEphemeral = false;
		size_t CallbackIndex = 0;
		if (argc > 0)
		{
			IArgumentPtr Arg0 = State.GetArgument(0).m_pArgument;
			if (!Arg0.IsNull() && Arg0->IsBoolean())
			{
				State.CheckBoolean(0, bEphemeral);
				CallbackIndex = 1;
			}
		}

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, CallbackIndex);
		if (pCallback.IsNull())
			pThis->m_Event.thinking(bEphemeral);
		else
			pThis->m_Event.thinking(bEphemeral, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_InteractionClass.RegisterFunction("editReply", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(0));
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);

		if (pCallback.IsNull())
			pThis->m_Event.edit_response(Msg);
		else
			pThis->m_Event.edit_response(Msg, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_InteractionClass.RegisterFunction("followUp", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		dpp::message Msg = BuildMessageFromArgument(State.GetArgument(0));
		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);

		if (pCallback.IsNull())
			pThis->m_Event.follow_up(Msg);
		else
			pThis->m_Event.follow_up(Msg, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	// Answers an "autocomplete" interaction with up to 25 suggestions:
	// autocomplete([{ name: "Shown text", value: "submitted value" }, ...], callback?)
	// Values are always sent as strings, so only use this on string options.
	g_InteractionClass.RegisterFunction("autocomplete", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();
		if (g_pBot == nullptr)
			return pState->SetError("discord: not connected, call init() first");

		dpp::interaction_response Response(dpp::ir_autocomplete_reply);

		IArgumentPtr ChoicesArg = ResolveJsonArgument(State.GetArgument(0).m_pArgument, false);
		if (!ChoicesArg.IsNull() && ChoicesArg->IsArray())
		{
			IArrayPtr pChoices;
			GALACTIC_CALL(ChoicesArg->GetInterface(Galactic3D::Interfaces::ID_Array, (void**)&pChoices));

			size_t Count = std::min<size_t>(pChoices->GetCount(), dpp::AUTOCOMPLETE_MAX_CHOICES);
			for (size_t i = 0; i < Count; i++)
			{
				IArgumentPtr ChoiceArg;
				GALACTIC_CALL(pChoices->GetAt(i, &ChoiceArg));
				if (!ChoiceArg->IsDictionary())
					continue;

				IDictionaryPtr pChoice;
				GALACTIC_CALL(ChoiceArg->GetInterface(Galactic3D::Interfaces::ID_Dictionary, (void**)&pChoice));

				std::string Name, Value;
				TryGetString(pChoice, "name", Name);
				if (!TryGetString(pChoice, "value", Value))
					Value = Name;

				// Discord caps both at 100 characters and rejects the whole reply otherwise.
				if (Name.empty() || Value.empty())
					continue;
				Name = dpp::utility::utf8substr(Name, 0, 100);
				Value = dpp::utility::utf8substr(Value, 0, 100);

				Response.add_autocomplete_choice(dpp::command_option_choice(Name, Value));
			}
		}

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 1);
		const dpp::interaction& Interaction = pThis->m_Event.command;
		if (pCallback.IsNull())
			g_pBot->interaction_response_create(Interaction.id, Interaction.token, Response);
		else
			g_pBot->interaction_response_create(Interaction.id, Interaction.token, Response, MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});

	g_InteractionClass.RegisterFunction("deferUpdate", [](Galactic3D::Interfaces::INativeState* pState, int32_t argc, void* pUser) {
		SDK_TRY;

		SDK::State State(pState);
		auto pThis = State.CheckThis<CDiscordInteraction, g_InteractionClass>();

		IFunctionPtr pCallback = OptionalCallback(State, pState, argc, 0);
		if (pCallback.IsNull())
			pThis->m_Event.reply();
		else
			pThis->m_Event.reply(MakeCompletion(pCallback));

		return true;

		SDK_ENDTRY;
	});
}

void ModuleUnregister()
{
	g_pBot.reset();

	// Everything below holds engine objects, which the engine frees right after this returns. This module
	// is never really unloaded (libdpp keeps it resident), so leaving them to our static destructors at
	// exit() writes into freed engine memory and corrupts the heap.
	{
		std::lock_guard<std::mutex> Lock(g_QueueMutex);
		g_EventQueue.clear(); // queued callbacks capture script functions
	}
	g_TriggerEventFunction = (Galactic3D::Interfaces::IFunction*)nullptr;
	g_NextCallback = IFunctionPtr();

	SDK::Class* Classes[] = { &g_ConnectionClass, &g_UserClass, &g_GuildClass, &g_GuildMemberClass,
		&g_ChannelClass, &g_RoleClass, &g_MessageClass, &g_InteractionClass };
	for (SDK::Class* pClass : Classes)
		pClass->m_pClass = (Galactic3D::Interfaces::IReflectedClass*)nullptr;
}
