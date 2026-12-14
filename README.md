# mod_discord

A Discord bot module for [GTA Connected](https://gtaconnected.com) and Mafia Connected servers, built on [D++](https://dpp.dev). Server scripts can send and edit messages, react to Discord events, register slash commands with buttons, select menus and autocomplete, and moderate members and roles. All of it runs from the server's own scripts, with no separate bot process to host.

The examples below are server-side JavaScript and use GTA Connected's function names (`message()`, `getClients()`, `OnPlayerChat` and so on). Check the Mafia Connected wiki where a name differs there.

- [Installing](#installing)
- [Creating the bot](#creating-the-bot)
- [Getting started](#getting-started)
- [How calls work](#how-calls-work)
- [API reference](#api-reference)
- [Object formats](#object-formats)
- [Examples](#examples)
- [Building](#building)
- [Limitations](#limitations)

## Installing

Download the file for your server from the [releases](../../releases), put it in the server's `modules/` folder, and list it in `server.xml` without the extension:

| Server | File | `server.xml` |
|---|---|---|
| Windows 64-bit | `mod_discord_x64.dll` | `<module src="modules/mod_discord_x64" />` |
| Windows 32-bit | `mod_discord_x86.dll` | `<module src="modules/mod_discord_x86" />` |
| Linux AMD64 | `mod_discord_amd64.so` | `<module src="modules/mod_discord_amd64" />` |
| Linux ARM64 | `mod_discord_arm64.so` | `<module src="modules/mod_discord_arm64" />` |

```xml
<modules>
	<module src="modules/mod_discord_x64" />
</modules>
```

Each file is self-contained: there are no extra DLLs or shared libraries to install. The Linux builds need glibc 2.34 or newer.

## Creating the bot

1. Create an application at the [Discord Developer Portal](https://discord.com/developers/applications), open **Bot**, and copy its token.
2. On the same page, under **Privileged Gateway Intents**, enable **Server Members Intent** and **Message Content Intent**. `init()` asks for both by default, and Discord refuses the connection if they're off. If you don't need them, pass your own intents to `init()` instead.
3. Invite the bot from **OAuth2 → URL Generator** with the `bot` and `applications.commands` scopes and the permissions it needs.

Keep the token out of resources that clients download. Server scripts are fine; a file in a `client` script or a public repository is not.

## Getting started

Every resource that uses the module needs four things:

1. **Declare the events** you handle with `addEvent()`. The module triggers them, but the server only accepts events that exist.
2. **Hand over `triggerEvent`** with `module.discord.getTriggerEvent(triggerEvent)` before `init()`. The module raises its events through it.
3. **Call `module.discord.poll()` regularly.** Discord traffic is handled on background threads, and `poll()` is where queued events and callbacks run on the script thread. Nothing fires without it.
4. **Call `close()` when the resource stops.**

```js
"use strict";

const BOT_TOKEN = "your-bot-token";
const POLL_INTERVAL_MS = 50;

let discord = null;
let pollTimer = null;

addEvent("OnDiscordReady");
addEvent("OnDiscordLog");

bindEventHandler("OnResourceStart", thisResource, function (event, resource) {
	if (typeof module.discord == "undefined") {
		console.log("mod_discord isn't loaded, check server.xml");
		return;
	}

	module.discord.getTriggerEvent(triggerEvent);
	discord = module.discord.init(BOT_TOKEN);

	pollTimer = setInterval(function () {
		module.discord.poll();
	}, POLL_INTERVAL_MS);
});

bindEventHandler("OnResourceStop", thisResource, function (event, resource) {
	if (pollTimer != null) {
		clearInterval(pollTimer);
	}
	if (discord != null) {
		discord.close();
	}
});

addEventHandler("OnDiscordReady", function (event) {
	console.log("Connected to Discord as " + module.discord.botUsername);
});

addEventHandler("OnDiscordLog", function (event, level, message) {
	if (level != "debug" && level != "trace") {
		console.log("[discord] [" + level + "] " + message);
	}
});
```

Only one connection can be open at a time. Calling `init()` again before `close()` throws.

## How calls work

**IDs are strings.** Discord IDs (users, channels, guilds, roles, messages) don't fit in a JavaScript number, so every ID the module takes or returns is a string. Write `"123456789012345678"`, not `123456789012345678`.

**Results come back through callbacks.** Anything that talks to Discord runs asynchronously and takes an optional callback as its last argument, called as `callback(error, result)` during a later `poll()`. `error` is `null` on success or a message string on failure. Without a callback, failures are logged as warnings.

**Methods on Discord objects need `setNextCallback()`.** The server engine passes functions and objects to free functions like `module.discord.init()`, but not to methods of module objects like `guild.getMember()` or `interaction.reply()`. For those:

- **Callbacks:** pass the callback through `module.discord.setNextCallback(callback)` right before the method call. The next call that accepts a callback takes it.
- **Objects and arrays:** pass `JSON.stringify(value)` instead. Message, reply, embed, component, bulk command and autocomplete arguments all accept JSON strings.

A small helper keeps that tidy:

```js
// Calls obj.method(...args) with callback attached, working around the engine
// not passing functions to methods of module objects.
function discordCall(obj, method, args, callback) {
	module.discord.setNextCallback(callback);
	try {
		obj[method].apply(obj, args);
	} finally {
		module.discord.clearNextCallback();
	}
}

discordCall(guild, "getMember", ["123456789012345678"], function (error, member) {
	if (error) {
		console.log("Couldn't fetch member: " + error);
		return;
	}
	console.log(member.user.username + " has " + member.roles.length + " roles");
});
```

`clearNextCallback()` drops the pending callback if the method threw before using it, so it can't attach to an unrelated call later.

## API reference

### `module.discord`

| Function | Description |
|---|---|
| `getTriggerEvent(triggerEvent)` | Gives the module the server's `triggerEvent` function. Call it before `init()`. |
| `init(token, [intents])` | Connects the bot and returns a `DiscordConnection`. Returns right away; wait for `OnDiscordReady` before registering commands. `intents` defaults to the standard intents plus members, message content, voice states, messages and reactions. |
| `poll()` | Runs queued events and callbacks. Call it every few dozen milliseconds. |
| `close()` | Disconnects and drops anything still queued. Same as `connection.close()`. |
| `setNextCallback(callback)` | Sets the callback for the next call that accepts one. See [How calls work](#how-calls-work). |
| `clearNextCallback()` | Drops a callback that no call used. |

| Property | Type | Description |
|---|---|---|
| `ready` | boolean | `true` once the bot is connected and `OnDiscordReady` has fired. |
| `botId` | string | The bot's user ID, or `""` before connecting. |
| `botUsername` | string | The bot's username, or `""` before connecting. |

### Constants

| Group | Constants |
|---|---|
| Intents, for `init()` | `DISCORD_INTENT_GUILDS`, `DISCORD_INTENT_GUILD_MEMBERS`, `DISCORD_INTENT_GUILD_BANS`, `DISCORD_INTENT_GUILD_VOICE_STATES`, `DISCORD_INTENT_GUILD_PRESENCES`, `DISCORD_INTENT_GUILD_MESSAGES`, `DISCORD_INTENT_GUILD_MESSAGE_REACTIONS`, `DISCORD_INTENT_DIRECT_MESSAGES`, `DISCORD_INTENT_MESSAGE_CONTENT`, `DISCORD_INTENT_DEFAULT`, `DISCORD_INTENT_ALL` |
| Activity, for `setPresence()` | `DISCORD_ACTIVITY_PLAYING`, `DISCORD_ACTIVITY_STREAMING`, `DISCORD_ACTIVITY_LISTENING`, `DISCORD_ACTIVITY_WATCHING`, `DISCORD_ACTIVITY_CUSTOM`, `DISCORD_ACTIVITY_COMPETING` |
| Status, for `setPresence()` | `DISCORD_STATUS_ONLINE`, `DISCORD_STATUS_IDLE`, `DISCORD_STATUS_DND`, `DISCORD_STATUS_INVISIBLE` |

Combine intents with `|`, for example `DISCORD_INTENT_GUILDS | DISCORD_INTENT_GUILD_MESSAGES`.

### Events

Declare each event you use with `addEvent()` first. Handlers receive the event object first, then the arguments below.

| Event | Arguments | Fires when |
|---|---|---|
| `OnDiscordReady` | none | The bot has connected. |
| `OnDiscordLog` | `level`, `message` | D++ logs something. `level` is `trace`, `debug`, `info`, `warning`, `error` or `critical`. |
| `OnDiscordMessage` | `message` (DiscordMessage) | A message is posted anywhere the bot can see, including its own messages. |
| `OnDiscordMessageDelete` | `messageId`, `channelId`, `guildId` | A message is deleted. |
| `OnDiscordMemberJoin` | `member` (DiscordGuildMember) | Someone joins a guild. |
| `OnDiscordMemberLeave` | `user` (DiscordUser), `guildId` | Someone leaves or is kicked. |
| `OnDiscordMemberUpdate` | `member` (DiscordGuildMember) | A member's nickname, roles or timeout change. |
| `OnDiscordRoleCreate` | `role` (DiscordRole) | A role is created. |
| `OnDiscordRoleDelete` | `roleId`, `guildId` | A role is deleted. |
| `OnDiscordBanAdd` | `user` (DiscordUser), `guildId` | Someone is banned. |
| `OnDiscordBanRemove` | `user` (DiscordUser), `guildId` | A ban is lifted. |
| `OnDiscordMemberJoinVoice` | `userId`, `channelId`, `guildId` | A member joins or switches voice channel. Also fires for everyone already in voice when the bot connects. |
| `OnDiscordMemberLeaveVoice` | `userId`, `null`, `guildId` | A member leaves voice. |
| `OnDiscordSlashCommand` | `interaction` (DiscordInteraction) | Someone runs one of the bot's slash commands. |
| `OnDiscordAutocomplete` | `interaction` (DiscordInteraction) | Someone types into an option registered with `autocomplete: true`. Answer within 3 seconds. |
| `OnDiscordButtonClick` | `interaction` (DiscordInteraction) | Someone clicks a button the bot sent. |
| `OnDiscordSelectMenu` | `interaction` (DiscordInteraction) | Someone picks from a select menu the bot sent. |

Interactions must be answered within 3 seconds with `reply()`, `deferReply()` or `deferUpdate()`, or Discord shows the user an error.

### DiscordConnection

Returned by `init()`. `cb` is the optional `callback(error, result)`; the result is listed where there is one.

| Method | Result | Description |
|---|---|---|
| `sendMessage(channelId, message, [cb])` | DiscordMessage | Sends a message. `message` is text or a [message object](#message). |
| `editMessage(channelId, messageId, message, [cb])` | DiscordMessage | Edits one of the bot's messages. |
| `deleteMessage(channelId, messageId, [cb])` | | Deletes a message. |
| `getMessage(channelId, messageId, [cb])` | DiscordMessage | Fetches a message. |
| `addReaction(channelId, messageId, emoji, [cb])` | | Reacts as the bot. `emoji` is a Unicode emoji or `name:id` for a custom one. |
| `removeReaction(channelId, messageId, emoji, [cb])` | | Removes the bot's own reaction. |
| `removeAllReactions(channelId, messageId, [cb])` | | Clears every reaction on a message. |
| `sendDirectMessage(userId, message, [cb])` | DiscordMessage | Sends a DM. |
| `getGuild(guildId, [cb])` | DiscordGuild | Fetches a guild. Needed for the guild methods below. |
| `getChannel(channelId, [cb])` | DiscordChannel | Fetches a channel. |
| `getUser(userId, [cb])` | DiscordUser | Fetches a user. |
| `registerGlobalCommand(definition, [cb])` | command ID | Creates or updates one global [slash command](#slash-command). Wait for `OnDiscordReady` first. |
| `bulkRegisterGlobalCommands(definitions, [cb])` | | Replaces **all** global commands with `definitions`. Commands left out are deleted. |
| `deleteGlobalCommand(commandId, [cb])` | | Deletes a global command. |
| `setPresence(text, [activity], [status])` | | Sets the bot's activity, such as "Playing 12/32 players". Defaults to `DISCORD_ACTIVITY_PLAYING` and `DISCORD_STATUS_ONLINE`. Returns `false` and does nothing until the bot is ready. |
| `close()` | | Disconnects. |

Global commands can take up to an hour to appear in every guild. Guild commands, registered through `DiscordGuild`, appear immediately and are better for testing.

### DiscordGuild

From `connection.getGuild()`. Member methods take the user's ID; the same actions are on `DiscordGuildMember` if you already have the member.

| Property | Type |
|---|---|
| `id`, `name`, `ownerId`, `iconUrl` | string |
| `memberCount` | number |

| Method | Result | Description |
|---|---|---|
| `getMember(userId, [cb])` | DiscordGuildMember | Fetches a member. |
| `getRole(roleId)` | DiscordRole or `null` | Looks up a role in the cache. Returns directly, with no callback. |
| `getRoles([cb])` | array of DiscordRole | Fetches all roles. |
| `kickMember(userId, [cb])` | | Kicks a member. |
| `banMember(userId, [deleteMessageSeconds], [cb])` | | Bans a user, optionally deleting their recent messages. |
| `unbanMember(userId, [cb])` | | Lifts a ban. |
| `timeoutMember(userId, seconds, [cb])` | | Times a member out. |
| `removeTimeout(userId, [cb])` | | Ends a timeout. |
| `setNickname(userId, nickname, [cb])` | | Sets a nickname. `""` resets it. |
| `addRole(userId, roleId, [cb])` | | Gives a member a role. |
| `removeRole(userId, roleId, [cb])` | | Takes a role away. |
| `setMemberMute(userId, muted, [cb])` | | Server-mutes or unmutes in voice. |
| `setMemberDeaf(userId, deafened, [cb])` | | Server-deafens or undeafens in voice. |
| `moveMemberVoiceChannel(userId, channelId, [cb])` | | Moves a member to another voice channel. `"0"` disconnects them. |
| `createRole(role, [cb])` | DiscordRole | Creates a [role](#role). |
| `editRole(roleId, role, [cb])` | DiscordRole | Changes the given role fields. |
| `deleteRole(roleId, [cb])` | | Deletes a role. |
| `registerCommand(definition, [cb])` | command ID | Creates or updates one guild [slash command](#slash-command). |
| `bulkRegisterCommands(definitions, [cb])` | | Replaces **all** of this guild's commands with `definitions`. Commands left out are deleted. |
| `deleteCommand(commandId, [cb])` | | Deletes a guild command. |

### DiscordGuildMember

| Property | Type | Description |
|---|---|---|
| `id` | string | The user's ID. |
| `guildId` | string | |
| `nickname` | string | `""` if none. |
| `roles` | array of string | Role IDs. |
| `communicationDisabledUntil` | number | Unix time the timeout ends, or `0`. |
| `user` | DiscordUser | |

| Method | Description |
|---|---|
| `kick([cb])` | Kicks the member. |
| `ban([deleteMessageSeconds], [cb])` | Bans the member. |
| `timeout(seconds, [cb])` | Times the member out. |
| `removeTimeout([cb])` | Ends a timeout. |
| `setNickname(nickname, [cb])` | Sets the nickname. |
| `addRole(roleId, [cb])` | Gives a role. |
| `removeRole(roleId, [cb])` | Takes a role away. |
| `setMute(muted, [cb])` | Server-mutes or unmutes in voice. |
| `setDeaf(deafened, [cb])` | Server-deafens or undeafens in voice. |
| `moveVoiceChannel(channelId, [cb])` | Moves to another voice channel. `"0"` disconnects. |

### DiscordUser

| Property | Type | Description |
|---|---|---|
| `id` | string | |
| `username` | string | The unique username. |
| `globalName` | string | The display name, or `""`. |
| `avatarUrl` | string | |
| `isBot` | boolean | |
| `mention` | string | `<@id>`, which pings the user when put in a message. |

### DiscordChannel

| Property | Type | Description |
|---|---|---|
| `id`, `name`, `guildId`, `topic` | string | |
| `type` | string | `text`, `voice`, `category`, `announcement`, `forum`, `stage`, `dm`, `group_dm`, `public_thread`, `private_thread`, `announcement_thread` or `unknown`. |

| Method | Result |
|---|---|
| `sendMessage(message, [cb])` | DiscordMessage |

### DiscordRole

| Property | Type | Description |
|---|---|---|
| `id`, `name`, `guildId` | string | |
| `color` | number | RGB, such as `0xFF0000`. |
| `position` | number | |
| `mentionable`, `hoisted` | boolean | `hoisted` roles show separately in the member list. |
| `permissions` | string | The permission bit field, as a string because it's too large for a number. |

### DiscordMessage

| Property | Type |
|---|---|
| `id`, `content`, `channelId`, `guildId` | string |
| `author` | DiscordUser |

`guildId` is `""` for direct messages. `content` is empty unless the Message Content intent is enabled, except in DMs and messages that mention the bot.

| Method | Result | Description |
|---|---|---|
| `edit(message, [cb])` | DiscordMessage | Edits the message (only the bot's own). |
| `delete([cb])` | | Deletes the message. |
| `addReaction(emoji, [cb])` | | Reacts as the bot. |

### DiscordInteraction

Passed to the slash command, autocomplete, button and select menu events.

| Property | Type | Description |
|---|---|---|
| `type` | string | `command`, `autocomplete`, `button` or `select`. |
| `commandName` | string | The slash command's name, or `""` for buttons and menus. |
| `subcommand` | string | The subcommand used, or `""`. |
| `options` | object | Option values by name, such as `{ player: "Bob", amount: 5 }`. User, channel and role options are DiscordUser, DiscordChannel and DiscordRole objects. |
| `focusedOption` | object or `null` | For `autocomplete`: `{ name, value }` of the option being typed into, where `value` is the text so far. |
| `customId` | string | The button's or menu's `customId`. |
| `values` | array of string | The picked values of a select menu. |
| `guildId`, `channelId`, `locale` | string | |
| `user` | DiscordUser | Who triggered it. |
| `member` | DiscordGuildMember or `null` | `null` in DMs. |

| Method | Description |
|---|---|
| `reply(message, [cb])` | Answers the interaction. Use `ephemeral: true` in a message object for a reply only the user sees. |
| `deferReply([ephemeral], [cb])` | Shows "thinking…" and gives you 15 minutes to `editReply()`. |
| `editReply(message, [cb])` | Replaces the reply or the deferred "thinking…" message. |
| `followUp(message, [cb])` | Sends another message after the reply. |
| `deferUpdate([cb])` | Acknowledges a button or menu click without sending anything. |
| `autocomplete(choices, [cb])` | Answers an autocomplete interaction with up to 25 `{ name, value }` choices. Values are sent as strings, so use it on string options. |

## Object formats

Pass these as `JSON.stringify(object)` to methods, as covered in [How calls work](#how-calls-work).

### Message

Anywhere a message is accepted, plain text works too.

```js
{
	content: "Text above the embeds",
	ephemeral: true,           // interaction replies only: visible to the user alone
	embeds: [{
		title: "Server status",
		description: "All systems go",
		url: "https://example.com",
		color: 0x2ECC71,           // or "#2ECC71"
		timestamp: 1765700000,     // Unix time
		author: { name: "Server", url: "https://example.com", iconUrl: "https://example.com/icon.png" },
		footer: { text: "Updated every minute", iconUrl: "https://example.com/icon.png" },
		image: { url: "https://example.com/map.png" },
		thumbnail: { url: "https://example.com/thumb.png" },
		fields: [
			{ name: "Players", value: "12/32", inline: true },
			{ name: "Uptime", value: "3h 12m", inline: true }
		]
	}],
	components: [                // rows, each an array of up to 5 buttons or 1 select menu
		[
			{ label: "Accept", customId: "accept", style: "success", emoji: "✅" },
			{ label: "Decline", customId: "decline", style: "danger" },
			{ label: "Website", url: "https://example.com" }
		],
		[
			{
				type: "select",
				customId: "pick_team",
				placeholder: "Choose a team",
				minValues: 1,
				maxValues: 1,
				options: [
					{ label: "Police", value: "police", description: "Serve and protect" },
					{ label: "Civilians", value: "civ", default: true }
				]
			}
		]
	]
}
```

Button `style` is `primary` (the default), `secondary`, `success`, `danger` or `link`. Giving a `url` makes a link button, which needs no `customId` and fires no event. Any component can be `disabled: true`.

### Slash command

```js
{
	name: "kick",                // lowercase, no spaces
	description: "Kick a player from the game server",
	dmPermission: false,
	nsfw: false,
	options: [
		{ type: "string", name: "player", description: "Player name", required: true, autocomplete: true },
		{ type: "string", name: "reason", description: "Why" },
		{
			type: "integer", name: "minutes", description: "Ban length",
			choices: [{ name: "One hour", value: 60 }, { name: "One day", value: 1440 }]
		}
	]
}
```

Option `type` is `string`, `integer`, `number`, `boolean`, `user`, `channel`, `role`, `mentionable`, `attachment`, `subcommand` or `subcommand_group`. Subcommands and groups hold their own `options`. An option can't have both `choices` and `autocomplete`.

### Role

```js
{ name: "VIP", color: 0xF1C40F, hoist: true, mentionable: false, permissions: 0 }
```

For `editRole()`, give only the fields you want to change.

## Examples

These build on the [getting started](#getting-started) script, with `discord` holding the connection and `discordCall()` from [How calls work](#how-calls-work). Remember to `addEvent()` each Discord event you handle.

### Relay chat between the game and Discord

```js
const RELAY_CHANNEL_ID = "123456789012345678";
const RELAY_COLOUR = toColour(114, 137, 218, 255);

addEvent("OnDiscordMessage");

// Game -> Discord
addEventHandler("OnPlayerChat", function (event, client, messageText) {
	if (module.discord.ready) {
		discord.sendMessage(RELAY_CHANNEL_ID, "**" + client.name + ":** " + messageText);
	}
});

// Discord -> game
addEventHandler("OnDiscordMessage", function (event, discordMessage) {
	if (discordMessage.channelId != RELAY_CHANNEL_ID || discordMessage.author.isBot) {
		return;
	}
	let name = discordMessage.author.globalName || discordMessage.author.username;
	message(`[Discord] ${name}: ${discordMessage.content}`, RELAY_COLOUR);
});
```

### Announce players joining and leaving

```js
const LOG_CHANNEL_ID = "123456789012345678";

addEventHandler("OnPlayerJoined", function (event, client) {
	discord.sendMessage(LOG_CHANNEL_ID, JSON.stringify({
		embeds: [{ description: `**${client.name}** joined the server`, color: 0x2ECC71 }]
	}));
});

addEventHandler("OnPlayerQuit", function (event, client, reason) {
	discord.sendMessage(LOG_CHANNEL_ID, JSON.stringify({
		embeds: [{ description: `**${client.name}** left the server`, color: 0xE74C3C }]
	}));
});
```

### Show the player count as the bot's status

```js
const PRESENCE_INTERVAL_MS = 30000;

function updatePresence() {
	discord.setPresence(getClients().length + "/" + server.maxClients + " players", DISCORD_ACTIVITY_PLAYING, DISCORD_STATUS_ONLINE);
}

addEventHandler("OnDiscordReady", function (event) {
	updatePresence();
	setInterval(updatePresence, PRESENCE_INTERVAL_MS);
});
```

### A `/players` slash command

```js
const GUILD_ID = "123456789012345678";

addEvent("OnDiscordSlashCommand");

addEventHandler("OnDiscordReady", function (event) {
	discord.getGuild(GUILD_ID, function (error, guild) {
		if (error) {
			console.log("Couldn't fetch guild: " + error);
			return;
		}
		discordCall(guild, "bulkRegisterCommands", [JSON.stringify([
			{ name: "players", description: "List who's online" }
		])], function (error) {
			if (error) {
				console.log("Couldn't register commands: " + error);
			}
		});
	});
});

addEventHandler("OnDiscordSlashCommand", function (event, interaction) {
	if (interaction.commandName != "players") {
		return;
	}
	let names = getClients().map(function (client) { return client.name; });
	interaction.reply(JSON.stringify({
		embeds: [{
			title: names.length + " online",
			description: names.length > 0 ? names.join("\n") : "Nobody is online",
			color: 0x3498DB
		}]
	}));
});
```

`bulkRegisterCommands()` replaces every command the bot has in that guild, so list all of them in one call.

### Autocomplete player names

Register the option with `autocomplete: true`, as in the `/kick` [definition](#slash-command), then answer as the user types:

```js
addEvent("OnDiscordAutocomplete");

addEventHandler("OnDiscordAutocomplete", function (event, interaction) {
	let typed = interaction.focusedOption.value.toLowerCase();
	let choices = getClients()
		.filter(function (client) { return client.name.toLowerCase().indexOf(typed) != -1; })
		.slice(0, 25)
		.map(function (client) { return { name: client.name, value: client.name }; });
	interaction.autocomplete(JSON.stringify(choices));
});
```

### Buttons

```js
const REPORTS_CHANNEL_ID = "123456789012345678";

addEvent("OnDiscordButtonClick");

function postReport(reporter, text) {
	discord.sendMessage(REPORTS_CHANNEL_ID, JSON.stringify({
		content: `Report from **${reporter}**: ${text}`,
		components: [[
			{ label: "Handled", customId: "report_handled", style: "success" },
			{ label: "Dismiss", customId: "report_dismiss", style: "secondary" }
		]]
	}));
}

addEventHandler("OnDiscordButtonClick", function (event, interaction) {
	if (interaction.customId == "report_handled") {
		interaction.reply(JSON.stringify({ content: `Marked as handled by ${interaction.user.mention}` }));
	} else if (interaction.customId == "report_dismiss") {
		interaction.reply(JSON.stringify({ content: "Dismissed.", ephemeral: true }));
	}
});
```

### Defer slow work

Anything that takes longer than 3 seconds, like a database query, should defer first:

```js
addEventHandler("OnDiscordSlashCommand", function (event, interaction) {
	if (interaction.commandName != "stats") {
		return;
	}
	interaction.deferReply(true);   // true: only the user sees it
	let text = buildStatsText(interaction.options.player);   // your slow lookup
	interaction.editReply(JSON.stringify({ content: text, ephemeral: true }));
});
```

### Moderate from the game

```js
const GUILD_ID = "123456789012345678";
const TIMEOUT_SECONDS = 600;

function timeoutDiscordUser(userId, adminName) {
	discord.getGuild(GUILD_ID, function (error, guild) {
		if (error) {
			console.log("Couldn't fetch guild: " + error);
			return;
		}
		discordCall(guild, "timeoutMember", [userId, TIMEOUT_SECONDS], function (error) {
			console.log(error ? "Timeout failed: " + error : adminName + " timed out " + userId);
		});
	});
}
```

The bot needs the matching Discord permission (here, Timeout Members), and its highest role must be above the target's.

## Building

Windows builds for Visual Studio use the `.bat` scripts in the repository root (`VS2022.bat` and so on).

To build every platform from Linux with Docker, without installing compilers:

```bash
cross/build-all.sh
```

That writes all four modules to `dist/`. Pass target names (`linux-amd64`, `linux-arm64`, `windows-x86`, `windows-x64`) to build only some. The first run downloads the build images and the OpenSSL and zlib sources; later runs reuse them.

D++ is a git submodule, so clone with `--recursive` or run `git submodule update --init` first.

## Limitations

- **No voice audio.** The bot can't join voice channels or play sound. Voice state events (`OnDiscordMemberJoinVoice` and `OnDiscordMemberLeaveVoice`) and the mute, deafen and move functions work.
- **Some methods only take plain objects.** `registerCommand()`, `registerGlobalCommand()`, `createRole()` and `editRole()` don't accept JSON strings yet. If one reports "Expected object", the engine didn't pass the object through: register commands with `bulkRegisterCommands()` or `bulkRegisterGlobalCommands()` instead.
- **One connection per server.** All resources share it, so only one should call `init()`.
