local M = {}

local registry = {}
local augroup_id = nil

local function clamp(val, lo, hi)
	if val < lo then
		return lo
	end
	if val > hi then
		return hi
	end
	return val
end

local function alpha_to_winblend(alpha)
	return math.floor((1 - clamp(alpha, 0.0, 1.0)) * 100 + 0.5)
end

local function ensure_dim_highlights()
	vim.api.nvim_set_hl(0, "PopupAlphaDimBorder", { link = "Comment", default = true })
	vim.api.nvim_set_hl(0, "PopupAlphaDimTitle", { link = "Comment", default = true })
end

local function apply_focus(win, focused)
	local entry = registry[win]
	if entry == nil then
		return
	end
	if not vim.api.nvim_win_is_valid(win) then
		registry[win] = nil
		return
	end

	local focus_val = 0
	local alpha = entry.unfocused_alpha
	if focused == 1 or focused == true then
		focus_val = 1
		alpha = entry.focused_alpha
	end

	entry.focused = focus_val
	entry.alpha = alpha
	vim.wo[win].winblend = alpha_to_winblend(alpha)

	if entry.dim_border then
		if focus_val == 1 then
			vim.wo[win].winhighlight = entry.orig_winhl
		else
			local suffix = "FloatBorder:PopupAlphaDimBorder,FloatTitle:PopupAlphaDimTitle"
			if entry.orig_winhl ~= "" then
				vim.wo[win].winhighlight = entry.orig_winhl .. "," .. suffix
			else
				vim.wo[win].winhighlight = suffix
			end
		end
	end
end

local function ensure_autocmds()
	if augroup_id ~= nil then
		return
	end
	ensure_dim_highlights()
	augroup_id = vim.api.nvim_create_augroup("PopupAlphaProtocol", { clear = true })

	vim.api.nvim_create_autocmd("ColorScheme", {
		group = augroup_id,
		callback = ensure_dim_highlights,
	})

	vim.api.nvim_create_autocmd("WinEnter", {
		group = augroup_id,
		callback = function()
			local cur_win = vim.api.nvim_get_current_win()
			for win, _ in pairs(registry) do
				if win == cur_win then
					apply_focus(win, 1)
				else
					apply_focus(win, 0)
				end
			end
		end,
	})

	vim.api.nvim_create_autocmd("WinLeave", {
		group = augroup_id,
		callback = function()
			local cur_win = vim.api.nvim_get_current_win()
			if registry[cur_win] ~= nil then
				apply_focus(cur_win, 0)
			end
		end,
	})

	vim.api.nvim_create_autocmd("FocusLost", {
		group = augroup_id,
		callback = function()
			for win, _ in pairs(registry) do
				apply_focus(win, 0)
			end
		end,
	})

	vim.api.nvim_create_autocmd("FocusGained", {
		group = augroup_id,
		callback = function()
			local cur_win = vim.api.nvim_get_current_win()
			if registry[cur_win] ~= nil then
				apply_focus(cur_win, 1)
			end
		end,
	})

	vim.api.nvim_create_autocmd("WinClosed", {
		group = augroup_id,
		callback = function(args)
			local closed_win = tonumber(args.match)
			if closed_win ~= nil then
				registry[closed_win] = nil
			end
		end,
	})
end

function M.set_focus(win, focus)
	apply_focus(win, focus)
end

function M.get_state(win)
	local entry = registry[win]
	if entry == nil then
		return nil
	end
	return {
		focus = entry.focused,
		alpha = entry.alpha,
		winblend = alpha_to_winblend(entry.alpha),
	}
end

function M.attach(win, buf, opts)
	if not vim.api.nvim_win_is_valid(win) then
		return
	end
	ensure_autocmds()

	local cfg = opts or {}
	local focused_alpha = 1.0
	local unfocused_alpha = 0.2
	local dim_border = true

	if type(cfg.focused_alpha) == "number" then
		focused_alpha = clamp(cfg.focused_alpha, 0.0, 1.0)
	end
	if type(cfg.unfocused_alpha) == "number" then
		unfocused_alpha = clamp(cfg.unfocused_alpha, 0.0, 1.0)
	end
	if cfg.dim_border == false then
		dim_border = false
	end

	local existing = registry[win]
	local orig_winhl = vim.wo[win].winhighlight
	if existing ~= nil then
		orig_winhl = existing.orig_winhl
	end

	registry[win] = {
		buf = buf,
		focused_alpha = focused_alpha,
		unfocused_alpha = unfocused_alpha,
		dim_border = dim_border,
		orig_winhl = orig_winhl,
		focused = 0,
		alpha = unfocused_alpha,
	}

	if vim.api.nvim_get_current_win() == win then
		apply_focus(win, 1)
	else
		apply_focus(win, 0)
	end
end

function M.detach(win)
	registry[win] = nil
end

return M
