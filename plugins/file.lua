local workspace = require("agent.workspace")
local images_runtime = require("agent.images")
local tool_output = require("agent.tool_output")

local plugin = {}

plugin.id = "file"
plugin.name = "File"
plugin.description = "Read file contents"
plugin.command = "/file"
plugin.async = false

local function list_dir(path)
	return io.popen("ls -1p -- " .. workspace.shell_quote(path) .. " 2>/dev/null")
end

local function read_embedded_asset(filename)
	local asset_path = workspace.embedded_asset_name(filename)
	if not asset_path then return nil end
	if not (capstan and type(capstan.embedded_asset) == "function") then
		return "❌ " .. filename .. " (embedded assets are unavailable)",
			"❌ Cannot open " .. filename .. ": embedded assets are unavailable"
	end
	local content, err = capstan.embedded_asset(asset_path)
	if type(content) ~= "string" then
		local message = tostring(err or "missing embedded asset")
		return "❌ " .. filename .. " (" .. message .. ")",
			"❌ Cannot open " .. filename .. ": " .. message
	end
	return "📄 " .. filename,
		string.format("📄 %s\n─────────────\n%s\n─────────────", filename, content)
end

plugin.autocomplete = {
  fetch = function(args)
    local dir = workspace.resolve_path(args[1] or ".")
    dir = dir:gsub("/+$", "")
    if dir == "" then dir = "." end
    local items = {}
    if dir ~= "." and dir ~= "/" then
      local parent = dir:match("^(.*/)") or "."
      parent = parent:gsub("/+$", "")
      if parent == "" then parent = "/" end
      table.insert(items, {text = "../", value = parent .. "/"})
    end
    local handle = list_dir(dir)
    if handle then
      for line in handle:lines() do
        if line ~= "" then
          local full = dir .. "/" .. line
          table.insert(items, {text = line, value = full})
        end
      end
      handle:close()
    end
    return items
  end,
  title = "Files",
  limit = 10,
  multi = true,
}

-- Line paging keeps large reads inside file_read instead of shell `sed -n` ranges.
local MAX_PAGE_LINES = 2000

local function read_page(tool_args)
	local offset = tonumber(tool_args.offset)
	local limit = tonumber(tool_args.limit)
	if tool_args.offset ~= nil and
		(not offset or offset ~= math.floor(offset) or offset < 1) then
		return nil, nil, "offset must be a positive integer"
	end
	if tool_args.limit ~= nil and
		(not limit or limit ~= math.floor(limit) or limit < 1) then
		return nil, nil, "limit must be a positive integer"
	end
	return offset or 1, math.min(limit or MAX_PAGE_LINES, MAX_PAGE_LINES), nil
end

-- Returns text, total lines, and the last line included. The byte budget keeps
-- the result under the generic output bound, so the model never sees a silent
-- truncation and always knows where to continue.
local function page_content(content, offset, limit, budget_bytes)
	if content == "" then return "", 0, 0 end
	local lines = {}
	for line in content:gmatch("([^\n]*)\n?") do lines[#lines + 1] = line end
	local total = #lines
	if offset > total then return "", total, offset - 1 end
	local picked, bytes, index = {}, 0, offset
	while index <= total and #picked < limit do
		local size = #lines[index] + 1
		if #picked > 0 and bytes + size > budget_bytes then break end
		picked[#picked + 1] = lines[index]
		bytes = bytes + size
		index = index + 1
	end
	return table.concat(picked, "\n"), total, offset + #picked - 1
end

local function requested_filenames(ctx)
	if type(ctx.tool_args) ~= "table" then
		return ctx.args or {}, false
	end
	return workspace.file_read_paths(ctx.tool_args), type(ctx.tool_args.paths) == "table"
end

function plugin.handler(ctx)
	local filenames, has_batch = requested_filenames(ctx)
	if #filenames == 0 then
		return "Usage: /file <filename...>", nil, false
	end
	local page_offset, page_limit, page_error
	if type(ctx.tool_args) == "table" then
		page_offset, page_limit, page_error = read_page(ctx.tool_args)
	end
	if page_error then
		return "❌ " .. page_error, "❌ Cannot open file: " .. page_error, false
	end
	page_offset = page_offset or 1
	page_limit = page_limit or MAX_PAGE_LINES

	local function resolve_filename(filename)
		local resolved = workspace.resolve_path(filename)
		local file, err = io.open(resolved, "rb")
		if file then
			return resolved, file, nil
		end

		if filename:match("/?README$") then
			local readme_base = workspace.resolve_path(filename)
			local candidates = {
				readme_base .. ".md",
				readme_base .. ".txt",
				readme_base .. ".markdown",
				readme_base:match("^(.*)/README$") and readme_base:gsub("README$", "readme.md") or workspace.resolve_path("readme.md"),
			}
			for _, candidate in ipairs(candidates) do
				file = io.open(candidate, "rb")
				if file then
					return candidate, file, nil
				end
			end
		end

		return filename, nil, err
	end

	local ui_parts = {}
	local llm_parts = {}
	local result_images = {}

	for _i, filename in ipairs(filenames) do
		local embedded_ui, embedded_llm = read_embedded_asset(filename)
		if embedded_ui then
			table.insert(ui_parts, embedded_ui)
			table.insert(llm_parts, embedded_llm)
			goto continue
		end
		if ctx.tool_args then
			if has_batch and workspace.is_sensitive_path(filename) then
				local resolved = workspace.resolve_path(filename)
				table.insert(ui_parts, "❌ " .. resolved .. " (batch reads cannot include sensitive paths)")
				table.insert(llm_parts, "❌ Cannot open " .. resolved .. ": batch reads cannot include sensitive paths; use path for this file")
				goto continue
			end
			local allowed, reason = workspace.model_path_allowed(filename, "read", {
				allow_outside_workspace = ctx.permission and ctx.permission.allow_outside_workspace
			})
			if not allowed then
				local resolved = workspace.resolve_path(filename)
				table.insert(ui_parts, "❌ " .. resolved .. " (" .. reason .. ")")
				table.insert(llm_parts, "❌ Cannot open " .. resolved .. ": " .. reason)
				goto continue
			end
		end
		local resolved_filename, file, err = resolve_filename(filename)
		if not file then
			local resolved = workspace.resolve_path(filename)
			local ls = list_dir(resolved)
			if ls then
				local contents = ls:read("*a")
				ls:close()
				if contents ~= "" then
					table.insert(ui_parts, "📁 " .. resolved)
					table.insert(llm_parts, "📁 " .. resolved .. "\n" .. contents)
				else
					table.insert(ui_parts, "❌ " .. resolved .. " (" .. err .. ")")
					table.insert(llm_parts, "❌ Cannot open " .. resolved .. ": " .. err)
				end
			else
				local resolved = workspace.resolve_path(filename)
				table.insert(ui_parts, "❌ " .. resolved .. " (" .. err .. ")")
				table.insert(llm_parts, "❌ Cannot open " .. resolved .. ": " .. err)
			end
		else
			local content = file:read("*a")
			file:close()
			if content == nil then
				local ls = list_dir(resolved_filename)
				local listed = ls and ls:read("*a") or ""
				if ls then ls:close() end
				if listed ~= "" then
					table.insert(ui_parts, "📁 " .. resolved_filename)
					table.insert(llm_parts, "📁 " .. resolved_filename .. "\n" .. listed)
				else
					table.insert(ui_parts, "❌ " .. resolved_filename .. " (could not read file or list directory)")
					table.insert(llm_parts, "❌ Cannot open " .. resolved_filename .. ": could not read file or list directory")
				end
			else
				local image, image_err = images_runtime.from_bytes(content)
				if image then
					table.insert(ui_parts, string.format("🖼 %s (%s, %d bytes)",
						resolved_filename, image.mime_type, image.bytes))
					table.insert(llm_parts, string.format("🖼 %s (%s, %d bytes; attached for visual inspection)",
						resolved_filename, image.mime_type, image.bytes))
					table.insert(result_images, image)
				elseif image_err == "too_large" then
					table.insert(ui_parts, "❌ " .. resolved_filename .. " (image exceeds 10 MiB limit)")
					table.insert(llm_parts, "❌ Cannot attach " .. resolved_filename .. ": image exceeds 10 MiB limit")
				elseif not images_runtime.is_text(content) then
					table.insert(ui_parts, string.format("📦 %s (%d-byte binary file)", resolved_filename, #content))
					table.insert(llm_parts, string.format("📦 %s is a %d-byte binary file; binary content was not inserted into the model request", resolved_filename, #content))
				else
					local max_bytes, max_lines = tool_output.limits()
					local budget = math.max(512, max_bytes - 256)
					local paged, total, last =
						page_content(content, page_offset, math.min(page_limit, max_lines), budget)
					local note
					if total == 0 then
						note = " (empty file)"
					elseif page_offset > total then
						note = string.format(" (offset %d is past %d lines)", page_offset, total)
					elseif last < total then
						note = string.format(" (lines %d-%d of %d)", page_offset, last, total)
						paged = paged .. string.format(
							"\n[... %d more lines. Continue with file_read offset=%d limit=%d]",
							total - last, last + 1, math.min(max_lines, MAX_PAGE_LINES))
					elseif page_offset > 1 then
						note = string.format(" (lines %d-%d of %d)", page_offset, last, total)
					end
					table.insert(ui_parts, "📄 " .. resolved_filename .. (note or ""))
					table.insert(llm_parts, string.format(
						"📄 %s%s\n─────────────\n%s\n─────────────",
						resolved_filename, note or "", paged
					))
				end
			end
		end
		::continue::
	end

	local ui_value = table.concat(ui_parts, "\n")
	local llm_value = table.concat(llm_parts, "\n\n")
	if #result_images > 0 then
		llm_value = {text = llm_value, images = result_images}
	end
	-- Only reader-generated summaries determine failure, never file contents.
	-- Keep all batch results for the model, but show the first actual error in UI.
	if ctx.tool_args then
		for _, part in ipairs(ui_parts) do
			if part:sub(1, #"❌ ") == "❌ " then
				return part, llm_value, false
			end
		end
	end
	return ctx:replace(ui_value, llm_value)
end

plugin.tool = {
	name = "file_read",
	description = "Read a local file, list a local directory, or read an embedded runtime asset from memory. For a Skill file starting with embedded:, pass the exact reference as path (e.g. embedded:skills/self-improvement/SKILL.md); do not resolve it on disk or search for a copy. Use path for one file; use paths to read several non-sensitive files in one call. External paths require permission. Use offset and limit to page a large file instead of shell commands like cat, sed, or head. Search contents with grep, not shell.",
	parameters = {
		type = "object",
		properties = {
			path = { type = "string", description = "Path to one file or directory to read. Either path or paths must be provided." },
			paths = {
				type = "array",
				items = { type = "string" },
				description = "Several non-sensitive paths to read together. External paths require permission. Either path or paths must be provided."
			},
			offset = { type = "integer", minimum = 1, description = "First line to return, 1-based. Use with limit for paged reads of large files." },
			limit = { type = "integer", minimum = 1, maximum = 2000, description = "Maximum lines to return starting at offset (default 2000)." }
		},
		minProperties = 1,
		additionalProperties = false,
	},
	permission = "file_read"
}

return plugin
