local workspace = require("agent.workspace")
local redact = require("agent.redact")
local tool_output = require("agent.tool_output")

local plugin = {
	id = "grep",
	name = "Grep",
	description = "Search file contents by regular expression",
	command = "/grep",
	async = false,
}

local DEFAULT_LIMIT = 100
local MAX_LIMIT = 2000
local TIMEOUT_SEC = 30

local function positive_integer(value, default)
	if value == nil then return default end
	local number = tonumber(value)
	if not number or number ~= math.floor(number) or number < 1 then return nil end
	return math.min(number, MAX_LIMIT)
end

-- Results are printed relative to the workspace root because tools.exec runs
-- there; external targets stay absolute.
local function search_target(requested)
	local root = workspace.configured_workspace_root()
	local resolved = workspace.resolve_path(requested or root)
	local prefix = root:gsub("/+$", "") .. "/"
	if resolved == root then return ".", root end
	if resolved:sub(1, #prefix) == prefix then
		return resolved:sub(#prefix + 1), root
	end
	return resolved, root
end

local function run_rg(argv)
	if not (tools and type(tools.exec) == "function") then
		return nil, "native process runner is unavailable"
	end
	local result = tools.exec(argv, TIMEOUT_SEC)
	if not result then return nil, "native process runner returned no result" end
	if result.cancelled then return nil, "search cancelled by user" end
	if result.timed_out then
		return nil, string.format("search timed out after %ds", TIMEOUT_SEC)
	end
	if result.exit == 127 then return nil, "ripgrep (rg) is required" end
	if result.exit ~= 0 and result.exit ~= 1 then
		return nil, (result.stderr and result.stderr ~= "") and result.stderr or ("exit " .. tostring(result.exit))
	end
	return result
end

local function readable_path(path, root, ctx)
	local requested = workspace.normalize_path(path, root)
	local real = workspace.realpath(requested)
	if not real or not workspace.model_path_allowed(requested, "read", ctx.permission) then return nil end
	for _, candidate in ipairs({requested, real}) do
		local decision, explicit = permit.check("file_read", candidate)
		local approved_target = ctx.permission and ctx.permission.target == candidate
		if decision == "deny" or (not approved_target and
			(decision ~= "allow" or (workspace.is_sensitive_path(candidate) and not explicit))) then
			return nil
		end
	end
	return search_target(real)
end

-- Enumerate names only; pass only individually approved files to the content
-- search. --maxdepth 0 also prevents a selected path from becoming a recursive
-- search if a directory replaces it between enumeration and search.
local function search(pattern, include, target, root, ctx, limit)
	if not (permit and type(permit.check) == "function") then
		return nil, "file permission checks are unavailable"
	end
	local requested = workspace.normalize_path(target, root)
	if not workspace.model_path_allowed(requested, "read", ctx.permission) then
		return nil, "search path is outside the allowed workspace or does not exist"
	end
	local list = { "rg", "--no-config", "--files", "--null" }
	if include then
		list[#list + 1], list[#list + 2] = "--glob", include
	end
	list[#list + 1], list[#list + 2] = "--", target == "-" and "./-" or target
	local files, err = run_rg(list)
	if not files then return nil, err end
	if files.truncated then return nil, "too many files to search; narrow path or include" end

	local base = { "rg", "--no-config", "--maxdepth", "0", "--line-number",
		"--no-heading", "--with-filename", "--color=never", "--regexp", pattern, "--" }
	local argv, lines, truncated, capture_limit = {table.unpack(base)}, {}, false, false
	local bytes, max_bytes = 0, tool_output.limits() - 256
	local function flush()
		if #argv == #base then return true end
		local result, reason = run_rg(argv)
		if not result then return nil, reason end
		capture_limit = result.truncated
		for line in (result.stdout or ""):gmatch("[^\n]+") do
			if #lines == limit then truncated = true; break end
			if bytes + #line + 1 > max_bytes then capture_limit = true; break end
			lines[#lines + 1] = line
			bytes = bytes + #line + 1
		end
		argv = {table.unpack(base)}
		return true
	end
	for name in (files.stdout or ""):gmatch("([^%z]+)%z") do
		local allowed = readable_path(name, root, ctx)
		if allowed then
			argv[#argv + 1] = allowed == "-" and "./-" or allowed
			if #argv == 128 then
				local ok, reason = flush()
				if not ok then return nil, reason end
				if truncated or capture_limit then break end
			end
		end
	end
	local ok, reason = flush()
	if not ok then return nil, reason end
	return lines, truncated, capture_limit
end

function plugin.handler(ctx)
	local args = type(ctx.tool_args) == "table" and ctx.tool_args or {}
	-- Manual /grep takes the pattern from its arguments; flags stay tool-only.
	local pattern = type(args.pattern) == "string" and args.pattern or
		table.concat(ctx.args or {}, " ")
	if pattern:match("^%s*$") then
		local message = "pattern must not be empty"
		return "❌ " .. message, "❌ " .. message, false
	end
	local limit = positive_integer(args.limit, DEFAULT_LIMIT)
	if not limit then
		local message = "limit must be a positive integer"
		return "❌ " .. message, "❌ " .. message, false
	end
	local include = type(args.include) == "string" and
		(args.include:match("^%s*(.-)%s*$")) or ""
	if include == "" then include = nil end

	local target, root = search_target(args.path)
	local lines, truncated, capture_limit = search(pattern, include, target, root, ctx, limit)
	if not lines then
		local message = "❌ " .. redact.text(truncated)
		return message, message, false
	end
	if #lines == 0 and not capture_limit then
		return ctx:replace("No matches found.", "No matches found.")
	end

	local text = table.concat(lines, "\n")
	if truncated then
		text = text .. ("\n[truncated at %d matches; narrow path or include, or raise limit]"):format(limit)
	end
	if capture_limit then
		text = text .. "\n[capture limit reached; narrow the search]"
	end
	text = redact.text(text)
	return ctx:replace(text, text)
end

plugin.tool = {
	name = "grep",
	description = "Search file contents with an extended regular expression and return `path:line:text` matches. Use this instead of shell grep or rg; narrow the search with path and include, then read a match with file_read offset/limit. Requires ripgrep and respects .gitignore. Only searches files permitted for reading.",
	parameters = {
		type = "object",
		properties = {
			pattern = { type = "string", description = "Extended regular expression to search for." },
			path = { type = "string", description = "File or directory to search. Defaults to the workspace root." },
			include = { type = "string", description = "Optional glob limiting searched files, e.g. \"*.lua\" or \"*.{c,h}\"." },
			limit = { type = "integer", minimum = 1, maximum = 2000, description = "Maximum matches to return (default 100, max 2000)." },
		},
		required = { "pattern" },
		additionalProperties = false,
	},
	permission = "file_read",
	permission_target = function(args)
		local requested = type(args.path) == "string" and args.path ~= "" and args.path or
			workspace.configured_workspace_root()
		local resolved = workspace.normalize_path(requested, workspace.runtime_workdir())
		return workspace.realpath(resolved) or resolved
	end,
}

return plugin
