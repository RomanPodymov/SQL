#include <mysql.h>
#include <mysqld_error.h>
#include <array>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <unistd.h>

namespace {

std::optional<std::filesystem::path> executableDirectory(const char* argv0) {
    if (!argv0 || !*argv0) {
        return std::nullopt;
    }

    const std::filesystem::path executable(argv0);
    if (executable.has_parent_path()) {
        return executable.parent_path();
    }

    const char* path = std::getenv("PATH");
    if (!path) {
        return std::nullopt;
    }

    std::string_view remaining(path);
    for (;;) {
        const auto separator = remaining.find(':');
        const auto entry = remaining.substr(0, separator);
        const std::filesystem::path directory(entry.empty() ? "." : entry);
        const auto candidate = directory / executable;
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error) && access(candidate.c_str(), X_OK) == 0) {
            return directory;
        }
        if (separator == std::string_view::npos) {
            return std::nullopt;
        }
        remaining.remove_prefix(separator + 1);
    }
}

class Catalog {
public:
    bool load(const std::filesystem::path& path) {
        std::ifstream file(path);
        if (!file) {
            return false;
        }
        std::unordered_map<std::string, std::string> loaded;
        for (std::string line; std::getline(file, line);) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (const auto equals = line.find('='); equals != std::string::npos) {
                loaded.emplace(line.substr(0, equals), line.substr(equals + 1));
            }
        }
        if (file.bad() || loaded.empty()) {
            return false;
        }
        strings = std::move(loaded);
        return true;
    }

    std::string text(const std::string& key) const {
        const auto found = strings.find(key);
        return found == strings.end() ? key : found->second;
    }

private:
    std::unordered_map<std::string, std::string> strings;
};

bool readLine(const std::string& prompt, std::string& value) {
    std::cout << prompt;
    return static_cast<bool>(std::getline(std::cin, value));
}

bool validateDescription(std::string_view description, const Catalog& catalog) {
    constexpr std::size_t maxCharacters = 255; // Matches ledger_entries.description.
    std::size_t characters = 0;
    for (std::size_t i = 0; i < description.size(); ++characters) {
        const auto first = static_cast<unsigned char>(description[i++]);
        if (first < 0x80) {
            continue;
        }

        const std::size_t extra = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        if (first < 0xc2 || first > 0xf4 || extra > description.size() - i) {
            std::cerr << catalog.text("entry.invalid_description_utf8") << '\n';
            return false;
        }

        // Exclude overlong sequences, surrogate code points, and values above U+10FFFF.
        const unsigned char minSecond = first == 0xe0 ? 0xa0 : first == 0xf0 ? 0x90 : 0x80;
        const unsigned char maxSecond = first == 0xed ? 0x9f : first == 0xf4 ? 0x8f : 0xbf;
        for (std::size_t j = 0; j < extra; ++j) {
            const auto byte = static_cast<unsigned char>(description[i++]);
            if (byte < (j == 0 ? minSecond : 0x80) || byte > (j == 0 ? maxSecond : 0xbf)) {
                std::cerr << catalog.text("entry.invalid_description_utf8") << '\n';
                return false;
            }
        }
    }

    if (characters > maxCharacters) {
        std::cerr << catalog.text("entry.description_too_long") << '\n';
        return false;
    }
    return true;
}

class MySQLThreadContext {
public:
    MySQLThreadContext() : initialized_(mysql_thread_init() == 0) {}

    ~MySQLThreadContext() {
        if (initialized_) {
            mysql_thread_end();
        }
    }

    MySQLThreadContext(const MySQLThreadContext&) = delete;
    MySQLThreadContext& operator=(const MySQLThreadContext&) = delete;

    bool initialized() const {
        return initialized_;
    }

private:
    bool initialized_;
};

std::string saveEntry(std::shared_ptr<MYSQL> connection,
                      std::array<std::string, 4> values, const Catalog& catalog) {
    MySQLThreadContext threadContext;
    if (!threadContext.initialized()) {
        return catalog.text("error.thread");
    }

    std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> statement(
        mysql_stmt_init(connection.get()), mysql_stmt_close
    );
    if (!statement) {
        return catalog.text("error.mysql") + " " + mysql_error(connection.get());
    }

    constexpr char insert[] =
        "INSERT INTO ledger_entries (entry_type, amount, description, category_id) "
        "VALUES (?, ?, ?, ?)";
    MYSQL_BIND parameters[4]{};
    for (std::size_t i = 0; i < values.size(); ++i) {
        parameters[i].buffer_type = MYSQL_TYPE_STRING;
        parameters[i].buffer = values[i].data();
        parameters[i].buffer_length = values[i].size();
    }

    if (values.back().empty()) {
        parameters[3] = {};
        parameters[3].buffer_type = MYSQL_TYPE_NULL;
    }

    if (mysql_stmt_prepare(statement.get(), insert, sizeof(insert) - 1) != 0 ||
        mysql_stmt_bind_param(statement.get(), parameters) != 0 ||
        mysql_stmt_execute(statement.get()) != 0) {
        return catalog.text("error.save") + " " + mysql_stmt_error(statement.get());
    }
    return catalog.text("entry.saved");
}

std::optional<std::string> chooseCategory(MYSQL* connection, bool income, const Catalog& catalog) {
    const char* query = income
        ? "SELECT id, name FROM categories WHERE entry_type = 'income' ORDER BY id"
        : "SELECT id, name FROM categories WHERE entry_type = 'expense' ORDER BY id";
    if (mysql_query(connection, query) != 0) {
        std::cerr << mysql_error(connection) << '\n';
        return std::nullopt;
    }
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> result(
        mysql_store_result(connection), mysql_free_result
    );
    if (!result) {
        std::cerr << mysql_error(connection) << '\n';
        return std::nullopt;
    }

    std::vector<std::string> ids;
    std::cout << "0. " << catalog.text("category.none") << '\n';
    while (auto row = mysql_fetch_row(result.get())) {
        ids.emplace_back(row[0]);
        std::cout << row[0] << ". " << row[1] << '\n';
    }

    std::string choice;
    while (readLine(catalog.text("category.prompt") + " ", choice)) {
        if (choice == "0") {
            return std::string{};
        }
        for (const auto& id : ids) {
            if (choice == id) {
                return id;
            }
        }
        std::cout << catalog.text("category.invalid") << '\n';
    }
    return std::nullopt;
}

void showEntries(MYSQL* connection, const Catalog& catalog) {
    constexpr char select[] =
        "SELECT ledger_entries.id, ledger_entries.created_at, ledger_entries.entry_type, "
        "ledger_entries.amount, ledger_entries.description, "
        "categories.name "
        "FROM ledger_entries LEFT JOIN categories ON categories.id = ledger_entries.category_id "
        "ORDER BY ledger_entries.id";
    if (mysql_query(connection, select) != 0) {
        std::cerr << mysql_error(connection) << '\n';
        return;
    }
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> result(
        mysql_store_result(connection), mysql_free_result
    );
    if (!result) {
        std::cerr << mysql_error(connection) << '\n';
        return;
    }

    if (mysql_num_rows(result.get()) == 0) {
        std::cout << catalog.text("entries.empty") << '\n';
        return;
    }

    std::cout << catalog.text("entries.header") << '\n';
    while (auto row = mysql_fetch_row(result.get())) {
        std::cout << row[0] << " | " << row[1] << " | "
                  << (std::string(row[2]) == "income" ? catalog.text("type.income") + " " : catalog.text("type.expense"))
                  << " | " << row[3] << " | " << (row[5] ? row[5] : catalog.text("category.none")) << " | " << row[4] << '\n';
    }
}

void showUsedCategories(MYSQL* connection, const Catalog& catalog) {
    constexpr char select[] =
        "SELECT categories.entry_type, categories.name, COUNT(*), SUM(ledger_entries.amount) "
        "FROM ledger_entries JOIN categories ON categories.id = ledger_entries.category_id "
        "GROUP BY categories.entry_type, categories.name "
        "ORDER BY categories.entry_type, categories.name";
    if (mysql_query(connection, select) != 0) {
        std::cerr << mysql_error(connection) << '\n';
        return;
    }
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> result(
        mysql_store_result(connection), mysql_free_result
    );
    if (!result) {
        std::cerr << mysql_error(connection) << '\n';
        return;
    }

    if (mysql_num_rows(result.get()) == 0) {
        std::cout << catalog.text("report.empty") << '\n';
        return;
    }

    std::cout << catalog.text("report.header") << '\n';
    while (auto row = mysql_fetch_row(result.get())) {
        std::cout << (std::string(row[0]) == "income" ? catalog.text("type.income") : catalog.text("type.expense"))
                  << " | " << row[1] << " | " << row[2] << " | " << row[3] << '\n';
    }
}

void editDescription(MYSQL* connection, const Catalog& catalog) {
    std::string input;
    if (!readLine(catalog.text("edit.id") + " ", input)) {
        return;
    }
    unsigned long long id = 0;
    const auto end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, id);
    if (parsed.ec != std::errc{} || parsed.ptr != end || id == 0) {
        std::cout << catalog.text("edit.invalid_id") << '\n';
        return;
    }

    std::string description;
    if (!readLine(catalog.text("edit.description") + " ", description)) {
        return;
    }
    if (!validateDescription(description, catalog)) {
        return;
    }

    std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> statement(
        mysql_stmt_init(connection), mysql_stmt_close
    );
    if (!statement) {
        std::cerr << catalog.text("error.mysql") << ' ' << mysql_error(connection) << '\n';
        return;
    }

    constexpr char update[] = "UPDATE ledger_entries SET description = ? WHERE id = ?";
    MYSQL_BIND parameters[2]{};
    parameters[0].buffer_type = MYSQL_TYPE_STRING;
    parameters[0].buffer = description.data();
    parameters[0].buffer_length = description.size();
    parameters[1].buffer_type = MYSQL_TYPE_LONGLONG;
    parameters[1].buffer = &id;
    parameters[1].is_unsigned = true;
    if (mysql_stmt_prepare(statement.get(), update, sizeof(update) - 1) != 0 ||
        mysql_stmt_bind_param(statement.get(), parameters) != 0 ||
        mysql_stmt_execute(statement.get()) != 0) {
        std::cerr << catalog.text("error.update") << ' ' << mysql_stmt_error(statement.get()) << '\n';
        return;
    }

    if (mysql_stmt_affected_rows(statement.get()) == 0) {
        std::cout << catalog.text("edit.no_change") << '\n';
    } else {
        std::cout << catalog.text("edit.updated") << '\n';
    }
}

int runMenu(std::weak_ptr<MYSQL> weakConnection, const Catalog& catalog) {
    std::future<std::string> pendingSave;
    auto finishSave = [&pendingSave] {
        if (pendingSave.valid()) {
            std::cout << pendingSave.get() << '\n';
        }
    };

    std::string choice;
    constexpr std::array menuKeys = {
        "menu.exit", "menu.income", "menu.expense", "menu.entries", "menu.edit", "menu.report"
    };
    std::string menu = "\n";
    for (std::size_t i = 1; i < menuKeys.size(); ++i) {
        menu += std::to_string(i) + ". " + catalog.text(menuKeys[i]) + '\n';
    }
    menu += "0. " + catalog.text(menuKeys[0]) + "\n> ";
    while (readLine(menu, choice)) {
        if (choice == "0") {
            break;
        }
        if (choice != "1" && choice != "2" && choice != "3" && choice != "4" && choice != "5") {
            std::cout << catalog.text("menu.invalid") << '\n';
            continue;
        }

        // The previous save must finish before this connection is used again.
        finishSave();
        auto connection = weakConnection.lock();
        if (!connection) {
            std::cerr << catalog.text("error.closed") << '\n';
            return 1;
        }

        if (choice == "1" || choice == "2") {
            std::string amount;
            if (!readLine(catalog.text("entry.amount") + " ", amount)) {
                break;
            }

            static const std::regex amountPattern("[0-9]{1,10}([.,][0-9]{1,2})?");
            if (!std::regex_match(amount, amountPattern) ||
                amount.find_first_of("123456789") == std::string::npos) {
                std::cout << catalog.text("entry.invalid_amount") << '\n';
                continue;
            }
            if (auto comma = amount.find(','); comma != std::string::npos) {
                amount[comma] = '.';
            }

            const bool income = choice == "1";
            auto category = chooseCategory(connection.get(), income, catalog);
            if (!category) {
                continue;
            }

            std::string description;
            if (!readLine(catalog.text("entry.description") + " ", description)) {
                break;
            }
            if (!validateDescription(description, catalog)) {
                continue;
            }

            std::array<std::string, 4> values = {
                income ? "income" : "expense", std::move(amount),
                std::move(description), std::move(*category)
            };
            pendingSave = std::async(std::launch::async, saveEntry,
                                     std::move(connection), std::move(values), std::cref(catalog));
        } else if (choice == "3") {
            showEntries(connection.get(), catalog);
        } else if (choice == "4") {
            editDescription(connection.get(), catalog);
        } else {
            showUsedCategories(connection.get(), catalog);
        }
    }
    finishSave();
    return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    std::string language = "en";
    if (argc == 3 && std::string_view(argv[1]) == "--lang") {
        language = argv[2];
    }
    if ((argc != 1 && (argc != 3 || std::string_view(argv[1]) != "--lang")) ||
        (language != "ru" && language != "en")) {
        std::cerr << "Usage: " << argv[0] << " [--lang ru|en]\n";
        return 1;
    }

    const auto relativePath = std::filesystem::path("locales") / (language + ".txt");
    Catalog catalog;
    if (!catalog.load(relativePath)) {
        const auto directory = executableDirectory(argv[0]);
        if (!directory || !catalog.load(*directory / relativePath)) {
            std::cerr << "Cannot load localization file: " << relativePath.string() << '\n';
            return 1;
        }
    }

    auto password = std::getenv("MYSQL_APP_PASSWORD");
    if (!password) {
        std::cerr << catalog.text("error.password") << '\n';
        return 1;
    }

    auto handle = mysql_init(nullptr);
    if (!handle) {
        std::cerr << catalog.text("error.initialize") << '\n';
        return 1;
    }
    std::shared_ptr<MYSQL> connection(handle, mysql_close);

    if (!mysql_real_connect(connection.get(), "127.0.0.1", "app_user",
                            password, "test_db", 3306, nullptr, 0)) {
        std::cerr << mysql_error(connection.get()) << '\n';
        return 1;
    }

    if (mysql_set_character_set(connection.get(), "utf8mb4") != 0) {
        std::cerr << mysql_error(connection.get()) << '\n';
        return 1;
    }

    constexpr char createCategories[] = R"sql(
        CREATE TABLE IF NOT EXISTS categories (
            id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
            name VARCHAR(100) NOT NULL,
            entry_type ENUM('income', 'expense') NOT NULL,
            UNIQUE (entry_type, name)
        ) ENGINE=InnoDB DEFAULT CHARACTER SET=utf8mb4
    )sql";
    if (mysql_query(connection.get(), createCategories) != 0) {
        std::cerr << catalog.text("error.create_categories") << ' '
                  << mysql_error(connection.get()) << '\n';
        return 1;
    }

    constexpr char createTable[] = R"sql(
        CREATE TABLE IF NOT EXISTS ledger_entries (
            id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
            created_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
            entry_type ENUM('income', 'expense') NOT NULL,
            amount DECIMAL(12, 2) NOT NULL CHECK (amount > 0),
            description VARCHAR(255) NOT NULL,
            category_id BIGINT UNSIGNED NULL,
            CONSTRAINT fk_ledger_category FOREIGN KEY (category_id) REFERENCES categories(id)
        ) ENGINE=InnoDB DEFAULT CHARACTER SET=utf8mb4
    )sql";
    if (mysql_query(connection.get(), createTable) != 0) {
        std::cerr << catalog.text("error.create_entries") << ' ' << mysql_error(connection.get()) << '\n';
        return 1;
    }

    if (mysql_query(connection.get(), "SHOW COLUMNS FROM ledger_entries WHERE Field = 'category_id'") != 0) {
        std::cerr << mysql_error(connection.get()) << '\n';
        return 1;
    }
    std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> columns(
        mysql_store_result(connection.get()), mysql_free_result
    );
    if (!columns) {
        std::cerr << mysql_error(connection.get()) << '\n';
        return 1;
    }
    const bool needsMigration = mysql_num_rows(columns.get()) == 0;
    columns.reset();
    constexpr char addCategoryColumn[] = R"sql(
        ALTER TABLE ledger_entries
            ADD COLUMN category_id BIGINT UNSIGNED NULL,
            ADD CONSTRAINT fk_ledger_category FOREIGN KEY (category_id) REFERENCES categories(id)
    )sql";
    if (needsMigration && mysql_query(connection.get(), addCategoryColumn) != 0 &&
        mysql_errno(connection.get()) != ER_DUP_FIELDNAME) {
        std::cerr << catalog.text("error.migrate") << ' '
                  << mysql_error(connection.get()) << '\n';
        return 1;
    }

    constexpr char seedCategories[] = R"sql(
        INSERT IGNORE INTO categories (name, entry_type) VALUES
            ('Зарплата', 'income'), ('Прочие доходы', 'income'),
            ('Еда', 'expense'), ('Транспорт', 'expense'),
            ('Жильё', 'expense'), ('Прочие расходы', 'expense')
    )sql";
    if (mysql_query(connection.get(), seedCategories) != 0) {
        std::cerr << catalog.text("error.seed") << ' '
                  << mysql_error(connection.get()) << '\n';
        return 1;
    }

    return runMenu(connection, catalog);
}
