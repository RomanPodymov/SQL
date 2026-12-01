#include <mysql.h>
#include <mysqld_error.h>
#include <array>
#include <charconv>
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <utility>
#include <vector>

namespace {

bool readLine(const char* prompt, std::string& value) {
    std::cout << prompt;
    return static_cast<bool>(std::getline(std::cin, value));
}

std::string saveEntry(std::shared_ptr<MYSQL> connection,
                      std::array<std::string, 4> values) {
    if (mysql_thread_init() != 0) {
        return "Не удалось инициализировать MySQL в фоновом потоке.";
    }
    struct MySQLThreadCleanup {
        ~MySQLThreadCleanup() { mysql_thread_end(); }
    } cleanup;

    std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> statement(
        mysql_stmt_init(connection.get()), mysql_stmt_close
    );
    if (!statement) {
        return std::string("Ошибка MySQL: ") + mysql_error(connection.get());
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
        return std::string("Запись не сохранена: ") + mysql_stmt_error(statement.get());
    }
    return "Запись сохранена.";
}

std::optional<std::string> chooseCategory(MYSQL* connection, bool income) {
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
    std::cout << "0. Без категории\n";
    while (auto row = mysql_fetch_row(result.get())) {
        ids.emplace_back(row[0]);
        std::cout << row[0] << ". " << row[1] << '\n';
    }

    std::string choice;
    while (readLine("Номер категории: ", choice)) {
        if (choice == "0") {
            return std::string{};
        }
        for (const auto& id : ids) {
            if (choice == id) {
                return id;
            }
        }
        std::cout << "Выберите номер из списка.\n";
    }
    return std::nullopt;
}

void showEntries(MYSQL* connection) {
    constexpr char select[] =
        "SELECT ledger_entries.id, ledger_entries.created_at, ledger_entries.entry_type, "
        "ledger_entries.amount, ledger_entries.description, "
        "COALESCE(categories.name, 'Без категории') "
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
        std::cout << "Записей пока нет.\n";
        return;
    }

    std::cout << "ID | Дата и время       | Тип    | Сумма | Категория | Описание\n";
    while (auto row = mysql_fetch_row(result.get())) {
        std::cout << row[0] << " | " << row[1] << " | "
                  << (std::string(row[2]) == "income" ? "Доход " : "Расход")
                  << " | " << row[3] << " | " << row[5] << " | " << row[4] << '\n';
    }
}

void showUsedCategories(MYSQL* connection) {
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
        std::cout << "Использованных категорий пока нет.\n";
        return;
    }

    std::cout << "Тип | Категория | Записей | Сумма\n";
    while (auto row = mysql_fetch_row(result.get())) {
        std::cout << (std::string(row[0]) == "income" ? "Доход" : "Расход")
                  << " | " << row[1] << " | " << row[2] << " | " << row[3] << '\n';
    }
}

void editDescription(MYSQL* connection) {
    std::string input;
    if (!readLine("ID записи: ", input)) {
        return;
    }
    unsigned long long id = 0;
    const auto end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, id);
    if (parsed.ec != std::errc{} || parsed.ptr != end || id == 0) {
        std::cout << "Введите положительный ID записи.\n";
        return;
    }

    std::string description;
    if (!readLine("Новое описание (можно оставить пустым): ", description)) {
        return;
    }

    std::unique_ptr<MYSQL_STMT, decltype(&mysql_stmt_close)> statement(
        mysql_stmt_init(connection), mysql_stmt_close
    );
    if (!statement) {
        std::cerr << "Ошибка MySQL: " << mysql_error(connection) << '\n';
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
        std::cerr << "Ошибка обновления: " << mysql_stmt_error(statement.get()) << '\n';
        return;
    }

    if (mysql_stmt_affected_rows(statement.get()) == 0) {
        std::cout << "Запись не найдена или описание уже совпадает.\n";
    } else {
        std::cout << "Описание обновлено.\n";
    }
}

int runMenu(std::weak_ptr<MYSQL> weakConnection) {
    std::future<std::string> pendingSave;
    auto finishSave = [&pendingSave] {
        if (pendingSave.valid()) {
            std::cout << pendingSave.get() << '\n';
        }
    };

    std::string choice;
    while (readLine("\n1. Добавить доход\n2. Добавить расход\n"
                    "3. Показать записи\n4. Изменить описание\n"
                    "5. Показать использованные категории\n0. Выйти\n> ", choice)) {
        if (choice == "0") {
            break;
        }
        if (choice != "1" && choice != "2" && choice != "3" && choice != "4" && choice != "5") {
            std::cout << "Выберите пункт от 0 до 5.\n";
            continue;
        }

        // The previous save must finish before this connection is used again.
        finishSave();
        auto connection = weakConnection.lock();
        if (!connection) {
            std::cerr << "Соединение с MySQL уже закрыто.\n";
            return 1;
        }

        if (choice == "1" || choice == "2") {
            std::string amount;
            if (!readLine("Сумма: ", amount)) {
                break;
            }

            static const std::regex amountPattern("[0-9]{1,10}([.,][0-9]{1,2})?");
            if (!std::regex_match(amount, amountPattern) ||
                amount.find_first_of("123456789") == std::string::npos) {
                std::cout << "Введите положительную сумму, например 125,50.\n";
                continue;
            }
            if (auto comma = amount.find(','); comma != std::string::npos) {
                amount[comma] = '.';
            }

            const bool income = choice == "1";
            auto category = chooseCategory(connection.get(), income);
            if (!category) {
                continue;
            }

            std::string description;
            if (!readLine("Описание (можно оставить пустым): ", description)) {
                break;
            }

            std::array<std::string, 4> values = {
                income ? "income" : "expense", std::move(amount),
                std::move(description), std::move(*category)
            };
            pendingSave = std::async(std::launch::async, saveEntry,
                                     std::move(connection), std::move(values));
        } else if (choice == "3") {
            showEntries(connection.get());
        } else if (choice == "4") {
            editDescription(connection.get());
        } else {
            showUsedCategories(connection.get());
        }
    }
    finishSave();
    return 0;
}

} // namespace

int main() {
    auto password = std::getenv("MYSQL_APP_PASSWORD");
    if (!password) {
        std::cerr << "Set MYSQL_APP_PASSWORD before running.\n";
        return 1;
    }

    auto handle = mysql_init(nullptr);
    if (!handle) {
        std::cerr << "Could not initialize MySQL client.\n";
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
        std::cerr << "Не удалось создать таблицу категорий: "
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
        std::cerr << "Не удалось создать таблицу: " << mysql_error(connection.get()) << '\n';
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
        std::cerr << "Не удалось обновить таблицу записей: "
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
        std::cerr << "Не удалось добавить начальные категории: "
                  << mysql_error(connection.get()) << '\n';
        return 1;
    }

    return runMenu(connection);
}
