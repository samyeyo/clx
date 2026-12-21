do
    local extern [[
static clx::MultiValue broken(clx::LState* L, const clx::LValue* args, size_t count)
{
    this_line_is_not_cpp;
    return clx::LValue();
}
]]
end
