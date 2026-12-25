# Иллюстрации руководства

Изображения из этой папки вставляются в текст через директивы
`[[figure:...]]` и `[[gallery:...]]`. Подписи и порядок находятся в `content/`;
номера рисунков сборщик присваивает автоматически.

## Плата и распиновка

| Файл | Источник | Примечание |
|---|---|---|
| `board_top.jpg` | `reference/from_owner/renders/Screenshot_1.jpg` | вид сверху |
| `board_iso.jpg` | `.../Screenshot_2.jpg` | изометрия сверху |
| `board_side_1.jpg` | `.../Screenshot_3.jpg` | вид сбоку |
| `board_side_2.jpg` | `.../Screenshot_4.jpg` | вид сбоку, другой ракурс |
| `board_iso_bottom.jpg` | `.../Screenshot_5.jpg` | изометрия снизу |
| `board_bottom.jpg` | `.../Screenshot_6.jpg` | вид снизу, разъём PluX22 |
| `pinlist_plux22.png` | `reference/from_owner/PinList1_annotated.png` | схема распиновки; добавлены номера выводов 1, 2, 21 и 22 |
| `pinlist_board.png` | правая часть `pinlist_plux22.png` | плата с номерами выводов, рис. 2; полная схема в текст не вставляется |
| `logo_white.png` | получен из `reference/branding/logo.png` | белый логотип для обложки |

Первые шесть файлов пересоздаются командой `python tools/crop_renders.py`.
Перед этим можно заменить исходные рендеры в `reference/from_owner/renders/`,
сохранив соответствие имён из таблицы. Скрипт обрезает белые поля; при другом
соотношении сторон проверьте вид изображения.

## Снимки интерфейса

Снимки сделаны с веб-интерфейса прошивки 0.39 (локальный сервер предпросмотра,
браузер Chromium, масштаб 2×). Значения на них демонстрационные.

| Файл | Раздел руководства |
|---|---|
| `settings_overview.png` | 3.2. Меню настроек |
| `control_page.png` | 4.1. Источник управления |
| `mode_panel.png` | 5.2. Режим управления |
| `bemf_wizard.png` | 5.3. Калибровка BEMF |
| `cv_editor.png` | 5.4. CV |
| `wifi_ap.png` | 5.5. Wi-Fi, точка доступа |
| `wifi_client.png` | 5.5. Wi-Fi, клиент |
| `ota_panel.png` | 5.6. Обновление прошивки |
| `factory_reset.png` | 5.7. Базовые настройки |
| `journal.png` | 5.8. Журнал |
| `sounds_library.png` | 6.1. Библиотека звуков |
| `pack_import.png` | 6.3. Импорт и экспорт ASP |
| `export_password.png` | 6.3. Импорт и экспорт ASP |
| `editor_mix.png` | 7.2. Открытие и структура окна |
| `editor_file_menu.png` | 7.3. Проекты |
| `editor_projects.png` | 7.3. Проекты |
| `editor_scheme.png` | 7.6. Звуковые схемы |
| `editor_simulator_controls.png` | 7.8. Симулятор |

`cv_editor.png` обрезан по верхней части панели CV, а
`editor_simulator_controls.png` — по верхней части панели симулятора.
При замене сохраняйте имена файлов; если меняется компоновка, поправьте
директивы в соответствующих файлах `content/`.

Для обновления интерфейса можно запустить локальный сервер предпросмотра
(`reference/preview/mock_server.py`) и снять новые изображения. Рабочие скрипты
съёмки сохранены в `reference/preview/capture_scripts/`; они требуют адаптации
путей, установленного Playwright и запущенного сервера.
