# SQL

The console ledger uses English by default. Launch it with `--lang ru` for Russian.

The program reads the UTF-8 translation files in `locales/`. Launch it from the repository root or place that folder next to the executable. In Xcode you can set the scheme's Run working directory to the repository root and add `--lang ru` under Arguments Passed On Launch to use Russian.

Each line in a translation file is a `key=value` pair. Category names and entry descriptions are stored in MySQL and are displayed as saved.
