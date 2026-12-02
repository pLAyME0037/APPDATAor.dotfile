local mason = require("mason")
local mason_lspconfig = require("mason-lspconfig")
local capabilities = require("cmp_nvim_lsp").default_capabilities()
local ignored_cell_codes = {
    ["E303"] = true, -- too many blank lines
    ["E391"] = true, -- blank line at end of file
    ["W391"] = true, -- blank line at end of file
}

local function is_ipynb_uri(uri)
    if type(uri) ~= "string" then
        return false
    end
    local lower = uri:lower()
    return lower:find("%.ipynb") ~= nil or lower:find("/%.ipynb%.nvim/") ~= nil
end

local orig_publish_diagnostics = vim.lsp.handlers["textDocument/publishDiagnostics"]
vim.lsp.handlers["textDocument/publishDiagnostics"] = function(err, result, ctx, config)
    if result and result.diagnostics and is_ipynb_uri(result.uri) then
        local filtered = {}
        for _, diag in ipairs(result.diagnostics) do
            local code = tostring(diag.code or "")
            local msg = tostring(diag.message or ""):lower()
            local is_junk = ignored_cell_codes[code]
                or msg:find("too many blank lines")
                or msg:find("blank line at end of file")
            if not is_junk then
                table.insert(filtered, diag)
            end
        end
        result.diagnostics = filtered
    end
    return orig_publish_diagnostics(err, result, ctx, config)
end

vim.lsp.config("pylsp", {
    capabilities = capabilities,
    settings = {
        pylsp = {
            plugins = {
                pycodestyle = {
                    ignore = { "E303", "E391", "W391" },
                },
            },
        },
    },
})

mason.setup({
    ui = {
        icons = {
            package_installed = "✓",
            package_pending = "➜",
            package_uninstalled = "✗",
        },
    },
    registries = {
        "github:mason-org/mason-registry",
        "github:Crashdummyy/mason-registry",
    },
})

vim.lsp.config("*", {
    capabilities = capabilities,
})

vim.lsp.config("lua_ls", {
    capabilities = capabilities,
    settings = {
        Lua = {
            diagnostics = { globals = { "vim" } },
        },
    },
})

mason_lspconfig.setup({
    automatic_enable = true,
})
