# Українська локалізація GTA 6

Відкритий репозиторій української локалізації GTA 6 (LarpCity). Містить JSON-файли з перекладом, вихідний код runtime-моду `GTA6 Localization.dll` та автономний Python-скрипт для самостійної збірки бінарної бази `uk_UA.locdb`.

> [!NOTE]
> Репозиторій не містить оригінальних файлів або текстів гри — у `translations/` зберігаються виключно хеші рядків та український переклад. Мод працює у пам'яті та не змінює жодного файлу в папці гри.

## Структура репозиторію

```text
gta6-ukrainian-localization/
├── translations/            # JSON-файли перекладу (core/, minigame/, story000/)
├── mod/
│   ├── gta6_localization.cpp  # Вихідний код C++20 runtime-моду (LOCDB v2)
│   └── build.cmd              # Скрипт компіляції GTA6 Localization.dll
├── release/
│   └── README.txt             # Користувацька інструкція, що входить у реліз
├── build_locdb.py           # Автономний Python-скрипт збірки uk_UA.locdb (stdlib only)
└── build.bat                # Збірка всього комплекту (uk_UA.locdb + DLL) у release/
```

## Вимоги для самостійної збірки

- **Для збірки `uk_UA.locdb`**: [Python 3.10+](https://www.python.org/downloads/) (зовнішні пакети не потрібні — використовується лише стандартна бібліотека).
- **Для компіляції `GTA6 Localization.dll`**: Windows 10/11 (x64) та [Visual Studio Build Tools](https://visualstudio.microsoft.com/downloads/) із компонентом **Desktop development with C++** (MSVC x64 + Windows SDK).

## Як зібрати локалізацію

### Варіант 1 — Повна збірка в один клік (Windows)

Запустіть у корені репозиторію:

```bat
build.bat
```

Скрипт збере у папку `release\`:
- `uk_UA.locdb` — бінарна база перекладу (`LOCDB v2`);
- `GTA6 Localization.dll` — скомпільований runtime-мод.

### Варіант 2 — Покроково

1. **Зібрати лише базу перекладу `.locdb`**:
   ```bat
   python build_locdb.py
   ```
   Корисні параметри:
   - `--translations-dir <шлях>` — шлях до папки з JSON (за замовчуванням `translations\`);
   - `--output <шлях>` — куди зберегти `.locdb` (за замовчуванням `release\uk_UA.locdb`).

2. **Скомпілювати `GTA6 Localization.dll`**:
   ```bat
   mod\build.cmd
   ```
   Скрипт автоматично знаходить встановлений Visual Studio / Build Tools через `vswhere.exe` і компілює `release\GTA6 Localization.dll`.

## Встановлення у гру (LarpCity)

Скопіюйте два файли з папки `release\` у папку модів `Larp\mods\`:
- `GTA6 Localization.dll`
- `uk_UA.locdb`

Після запуску гри український переклад підхопиться автоматично (мод сам знаходить перший `*.locdb` поруч із DLL). За потреби можна створити опціональний `GTA6 Localization.ini` (наприклад, щоб задати `active_db=...`, увімкнути `hot_reload=1`, `log=1` або `lqa_log=1`).

## Формат JSON-файлів у `translations/`

Кожен файл відповідає одній таблиці `.yldb` і містить лише перекладені рядки:

```json
{
  "source": "core",
  "file": "global.yldb",
  "ngroups": 1,
  "table_fingerprint": "0123456789abcdef",
  "entry_count": 1,
  "entries": [
    {
      "hash": "0x1a2b3c4d",
      "uk": "Український переклад"
    }
  ]
}
```

- `table_fingerprint` використовується для точного розв'язання колізій 32-бітних хешів між різними таблицями гри.
- Не використовуйте нульові байти (`\u0000`) та зберігайте теги форматування гри (`~n~`, `~INPUT_*~`, `%s`, `~r~` тощо).

## Підтримка проєкту

Якщо вам подобається українська локалізація і ви хочете підтримати автора, можна задонатити на Donatello:
https://donatello.to/tarsus

## Ліцензія

Проєкт поширюється за ліцензією [MIT](LICENSE).

