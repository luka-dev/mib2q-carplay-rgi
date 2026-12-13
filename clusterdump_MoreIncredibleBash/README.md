# Cluster dump (M.I.B.)

A read-only dump of how the head unit feeds the instrument cluster. It is meant for cars
**without a Virtual Cockpit** whose analog cluster still shows the stock navigation map
("Top-Kombi", map sent over MOST). The dumps help with ongoing work to adapt the
CarPlay cluster map to that screen. **That support is still in development and is not in
the installer yet.** The dump itself runs on any Audi MHI2Q.

It changes nothing on the unit: no file under `/mnt/app` or `/mnt/system`, no coding,
persistence or EEPROM write, no service started or stopped. `dmdt` is used only with
`gs`/`gd`/`gc` (print) and `ts` (screenshot to a temporary file in RAM, removed after
copying), never with `dc`/`sc`/`sb`/`dm`. Each command is stopped after 15 s.

## Run it

1. Copy this folder's `mod` to the root of your M.I.B. SD card (it replaces `mod/custom.sh`
   and `mod/command.sh`; copy the CarPlay installer again before installing the mod later).
2. Park, ignition on. Start the stock navigation with a route and show the map on the
   cluster. Open the Green Engineering Menu → **m.i.b. → Advanced Settings → Run Custom
   Script** (**Run individual script** on M.I.B. V3.7.1 and older). Wait for `DONE`
   (about 20–30 s).
3. Connect the iPhone by USB, open Apple Maps or Google Maps with a route, run the script again.
4. Send the `cluster_dump` folder from the card (`001`, `002`, ...). `sloginfo.txt` may
   contain your phone's name: look through it before posting it publicly.

## What is saved

| File | Content |
| --- | --- |
| `info.txt` | run number, unit clock, cluster map mode (FPK / MOST / none) |
| `dmdt_gs.txt`, `dmdt_gd.txt`, `dmdt_gc.txt` | displays and resolutions, displayables, contexts |
| `screen_0.png`, `screen_1.png`, `screen_4.png` | what the DisplayManager draws for the centre screen and the cluster |
| `cluster_coding.txt`, `hmi_ls.txt` | cluster coding and the map flag files |
| `pidin_*.txt`, `ves_*.txt`, `mlb_ls.txt`, `sloginfo.txt` | processes, video encoder, MOST channels, system log |
| `files/` | version files, display, video encoder and DIO configs |

---

# Дамп приборки (M.I.B.)

Скрипт только читает. Он сохраняет, как голова передаёт изображение на приборку, и нужен
для машин **без Virtual Cockpit**, у которых аналоговая приборка показывает карту штатной
навигации («Top-Kombi», карта идёт по MOST). Дампы нужны для доработки: вывод карты CarPlay
на такую приборку **ещё в разработке и в установщике пока нет**. На блоке ничего не меняется.

1. Скопируйте папку `mod` отсюда в корень SD-карты с M.I.B. (`mod/custom.sh` и
   `mod/command.sh` заменятся; перед установкой мода скопируйте установщик заново).
2. Машина стоит, зажигание включено. Запустите штатную навигацию с маршрутом, выведите
   карту на приборку. Инженерное меню → **m.i.b. → Advanced Settings → Run Custom Script**
   (в M.I.B. V3.7.1 и старше — **Run individual script**). Дождитесь `DONE` (20–30 с).
3. Подключите iPhone по USB, откройте Apple Maps или Google Maps с маршрутом и запустите
   скрипт ещё раз.
4. Пришлите папку `cluster_dump` с карты (`001`, `002`, ...). В `sloginfo.txt` может быть
   имя телефона — просмотрите его перед публичной отправкой.
