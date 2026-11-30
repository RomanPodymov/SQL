#include <mysql.h>
#include <cstdlib>
#include <iostream>
#include <memory>

int main() {
    const char* password = std::getenv("MYSQL_APP_PASSWORD");
    if (password == nullptr) {
        std::cerr << "Set MYSQL_APP_PASSWORD before running.\n";
        return 1;
    }

    std::unique_ptr<MYSQL, decltype(&mysql_close)> connection(
        mysql_init(nullptr), mysql_close
    );
    if (!connection) {
        std::cerr << "Could not initialize MySQL client.\n";
        return 1;
    }

    if (!mysql_real_connect(connection.get(), "127.0.0.1", "app_user",
                            password, "test_db", 3306, nullptr, 0)) {
        std::cerr << mysql_error(connection.get()) << '\n';
        return 1;
    }

    if (mysql_query(connection.get(), "SELECT DATABASE(), VERSION()") != 0) {
        std::cerr << mysql_error(connection.get()) << '\n';
        return 1;
    }

    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> result(
        mysql_store_result(connection.get()), mysql_free_result
    );
    if (!result) {
        std::cerr << mysql_error(connection.get()) << '\n';
        return 1;
    }

    if (MYSQL_ROW row = mysql_fetch_row(result.get())) {
        std::cout << "Database: " << row[0] << '\n'
                  << "MySQL version: " << row[1] << '\n';
        return 0;
    }

    std::cerr << "The query returned no rows.\n";
    return 1;
}
