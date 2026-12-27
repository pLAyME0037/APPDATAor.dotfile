local M = {
	hex_mode = false,
	assembly_mode = false,
	current_tab_idx = 1,
	handlers = {
		toggle_hex = nil,
		toggle_assembly = nil,
	},
}

function M.register_handlers(handlers)
	if type(handlers) ~= "table" then
		return
	end
	if type(handlers.toggle_hex) == "function" then
		M.handlers.toggle_hex = handlers.toggle_hex
	end
	if type(handlers.toggle_assembly) == "function" then
		M.handlers.toggle_assembly = handlers.toggle_assembly
	end
end

function M.toggle_hex_mode()
	if type(M.handlers.toggle_hex) == "function" then
		return M.handlers.toggle_hex()
	end
	M.hex_mode = not M.hex_mode
	return M.hex_mode
end

function M.toggle_assembly_mode()
	if type(M.handlers.toggle_assembly) == "function" then
		return M.handlers.toggle_assembly()
	end
	M.assembly_mode = not M.assembly_mode
	return M.assembly_mode
end

return M
