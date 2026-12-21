-- calendar.lua -- two native functions from the C++20 <chrono> calendar

extern [[
#include <chrono>

//------------------ weekday_name: English weekday name for one date
static clx::MultiValue weekday_name(clx::LState* L, const clx::LValue* args, size_t count)
{
    if (count < 3)
        clx::arg_error(L, 3, "integer");
    using namespace std::chrono;
    year_month_day date{ year{ static_cast<int>(clx::check_integer(L, args[0])) },
        month{ static_cast<unsigned>(clx::check_integer(L, args[1])) },
        day{ static_cast<unsigned>(clx::check_integer(L, args[2])) } };
    if (!date.ok())
        clx::error(L, "invalid date");
    weekday wd{ sys_days{ date } };
    static const char* const names[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    return clx::string(L, names[static_cast<unsigned>(wd.c_encoding())]);
}

//------------------ is_leap_year: true when February has 29 days
static clx::MultiValue is_leap_year(clx::LState* L, const clx::LValue* args, size_t count)
{
    if (count < 1)
        clx::arg_error(L, 1, "integer");
    return clx::LValue(std::chrono::year{ static_cast<int>(clx::check_integer(L, args[0])) }.is_leap());
}
]]

print(weekday_name(2024, 2, 29)) -- Thursday
print(is_leap_year(2024))        -- true
print(is_leap_year(2023))        -- false
