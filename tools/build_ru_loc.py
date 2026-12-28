#!/usr/bin/env python3
"""Build Russian localization bundle (ru_loc.bin) and preview font sheets.

Extracts Russian TEXT translations from the ViT Co PS2 SLUS-20680 ISO (decoded
from ViT Co's custom single-byte encoding into clean UTF-8 / CP1251 with fixed
tags, sentence casing, PSP terminology, and missing strings translated) and
builds extended Cyrillic PSP T4 swizzled font atlases:
  - font1_sb (256x256 T4): original English glyphs + ViT Co SpongeBob Cyrillic
  - font_sb  (256x512 T4): original English glyphs + antialiased Arial Cyrillic

Outputs stay in data/private/ (never committed to git).
"""
from __future__ import annotations

import argparse
import ctypes
import ctypes.wintypes as wt
import json
import re
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import hip  # noqa: E402
import ps2_iso  # noqa: E402
import ps2_texture  # noqa: E402

RLOC_MAGIC = b"RLOC"
RLOC_VERSION = 3

FONT_SB_TEX_ID = 0x6B31F46F
FONT1_SB_TEX_ID = 0xD4695054

# Extra CP1251 codepoints appended after original char_set entries.
# MUST match the patched default_font_assets[] in tools/build_port.py!
FONT1_EXTRA_CP1251 = (
    list(range(0xC0, 0xE0))  # А..Я (32)
    + [0xA8, 0xAB, 0xBB, 0xB9, 0x97]  # Ё « » № — (5)
)  # 71 + 37 = 108 glyphs (fits in 256x256, y < 176)

FONT_SB_EXTRA_CP1251 = (
    list(range(0xC0, 0xE0))  # А..Я (32)
    + list(range(0xE0, 0x100))  # а..я (32)
    + [0xA8, 0xB8, 0xAB, 0xBB, 0xB9, 0x97]  # Ё ё « » № — (6)
)  # 125 + 70 = 195 glyphs (fits in 256x512, y < 308)

# Exact ViT Co single-byte decoding table derived from font1_sb_ru.png
VITCO_BYTE_TO_CHAR = {
    ord("A"): "А",
    ord("B"): "В",
    ord("C"): "С",
    ord("E"): "Е",
    ord("H"): "Н",
    ord("K"): "К",
    ord("M"): "М",
    ord("O"): "О",
    ord("P"): "Р",
    ord("T"): "Т",
    ord("X"): "Х",
    ord("Y"): "У",
    ord("~"): "Ъ",
    ord("Q"): "Ь",
    ord("_"): "Ы",
    ord("&"): "Щ",
    ord("<"): "Ю",
    ord(">"): "Я",
    ord("+"): "Э",
    0xFC: "Б",
    0xFB: "Д",
    0xF9: "Ж",
    0xE2: "З",
    0xE4: "И",
    0xE0: "Й",
    0xEA: "Л",
    0xE8: "П",
    0xE9: "Ф",
    0xEE: "Г",
    0xF6: "Ц",
    0xF4: "Ч",
    0xE7: "Ш",
}

# Slot index in ViT Co font1_sb (256x256, 18x22, 14 cols) for each uppercase Cyrillic letter
VITCO_FONT1_SLOTS = {
    0xC0: 4,   # А (A)
    0xC1: 56,  # Б
    0xC2: 5,   # В (B)
    0xC3: 65,  # Г
    0xC4: 57,  # Д
    0xC5: 8,   # Е (E)
    0xC6: 58,  # Ж
    0xC7: 59,  # З
    0xC8: 60,  # И
    0xC9: 61,  # Й
    0xCA: 14,  # К (K)
    0xCB: 62,  # Л
    0xCC: 16,  # М (M)
    0xCD: 11,  # Н (H)
    0xCE: 18,  # О (O)
    0xCF: 63,  # П
    0xD0: 19,  # Р (P)
    0xD1: 6,   # С (C)
    0xD2: 23,  # Т (T)
    0xD3: 28,  # У (Y)
    0xD4: 64,  # Ф
    0xD5: 27,  # Х (X)
    0xD6: 66,  # Ц
    0xD7: 67,  # Ч
    0xD8: 68,  # Ш
    0xD9: 49,  # Щ
    0xDA: 0,   # Ъ
    0xDB: 46,  # Ы
    0xDC: 20,  # Ь
    0xDD: 70,  # Э
    0xDE: 52,  # Ю
    0xDF: 53,  # Я
}

# Hand-fixed overrides for truncated ViT Co tags, truncated UI labels,
# untranslated English strings, PS2-specific wording, and the 4 bonus trailer titles.
# Keys may be "ASSETID" (applies to all scenes) or "SCENE:ASSETID" (scene-specific).
MANUAL_OVERRIDES: dict[str, str] = {
    # Truncated ViT Co closing tags repaired cleanly:
    "A7676470": "Этого робота зовут {i:keyword}Арф{reset:c}. Используйте против него {i:keyword}шар-боулинг{reset:c}.",
    "1C66020B": "{red=.3}{blue=0}{green=0}Морской Супермен: {reset:color}",
    "8864AE3E": "{red=.3}{blue=0}{green=0}Кассир: {reset:color}",
    "1B72D030": "{red=.3, blue=0, green=0}Летучий Голландец: {reset:color}",
    "12C22758": "{i:boattendant_name_text}Приятного просмотра!{signal:1;need}",
    "37C3ED46": "{sound:sbhb01024;speaker=pc}{i:spongebob_name_text}Попался, Бабл-Бадди!",
    "4C5ECE3F": "{sound:BOHB001_c}{i:boattendant_name_text}Здравствуйте, сэр, чем я могу помочь?{page_break}{sound:sbhb01036;speaker=pc}{i:spongebob_name_text}Один билет в кино, любезнейший.{page_break}Заплатить 40 000 блестяшек за вход в {i:keyword}Кинотеатр{reset:c}?{wait;prompt=yesno}",
    "65BF2EE7": "{i:boattendant_name_text}Здравствуйте, сэр, чем я могу помочь?{page_break}{insert:spongebob_name_text}Один билет в кино, любезнейший.{page_break}{i:boattendant_name_text}Да, сэр.{page_break}Заплатить 40 000 блестяшек за вход в Кинотеатр?{wait;prompt=yesno}",
    "D4F84AE7": "{i:boattendant_name_text}Здравствуйте, сэр, чем я могу помочь?{page_break}{sound:sbhb01036;speaker=pc}{insert:spongebob_name_text}Один билет в кино, любезнейший.{page_break}{i:boattendant_name_text}Да, сэр.{page_break}Заплатить 40 000 блестяшек за вход в Кинотеатр?{wait;prompt=yesno}",
    "17BAD80A": "Выйти из: {var:CurrentScene}",
    "4D77E164": "{red=0}{blue=0}{green=0.2}Автосохранение{~:c}",
    "GY02:70056C85": "{signal:19}{signal:0}{teleport}{signal:2}{sound:SBGY010;speaker=pc}{insert:spongebob_name_text}Эй, на мостике, Мр. Сквидвард! Начинай драить палубу!{wait;prompt}{page_break}{signal:3}{sound:SQGY02001}{insert:squidward_name_text}Спешу и падаю, шутник. Разве тебе не нужна Платиновая Взбивалка?{wait;prompt}{page_break}{signal:4}{sound:SBGY011;speaker=pc}{insert:spongebob_name_text}Это «{i:keyword}Золотая Лопатка{reset:c}».{wait;prompt}{page_break}{signal:3}{sound:SQGY02002}{insert:squidward_name_text}Да мне без разницы. Одна лежит вон там.{wait:2;prompt}{signal:5}",
    "SM04:4FE74C1F": "{signal:0}{signal:1}{signal:5;need}{teleport}{sound:LLSM001_b}{insert:larry_name_text}С моим аэродинамическим телосложением я просто создан для скорости! Но я отдам тебе {i:keyword}Золотую Лопатку{reset:c}, если побьёшь мой рекорд.{page_break}Принимаешь вызов на время?{wait;prompt=yesno}",
    "JF04:C3AA656E": "Используйте трамплин, чтобы попасть к {i:keyword}Скале Медуз{reset:c}",
    # ViT Co truncated menu / level / task / dialogue words repaired cleanly:
    "76CC4BC7": "Настройки",
    "16D95009": "Бонусы",
    "534949A0": "Бонусы",
    "0D18B641": "Громкость{n}музыки",
    "7AB42B11": "Громкость{n}звуков",
    "995E21C8": "Настройка{n}экрана",
    "B1A3D0EF": "Лаборатория Чам Бакет",
    "0C4FE4F0": "Сохранение завершено!",
    "1850083D": "Озеро на кладбище",
    "4D8799B1": "Логово супергероев",
    "876AEE1E": "Битва с Робо-Сэнди",
    "0AB367C1": "Все башни сброшены",
    "DB02:AF1FF3CC": "Вы проиграли.{n}Попробуйте снова.",
    "GL01:C514035F": "{insert:mrspuff_name_text}СпанчБоб! Пожалуйста, помоги!",
    "HB01:99A69087": "Я сказал, убирайся!",
    "HB03:233CDCA1": "{sound:SQHB004}{insert:squidward_name_text}Ты загораживаешь мне свет!",
    "HB09:543AF72B": "Швыряльщик",
    "1CAF4E55": "Изучить приёмы Сэнди",
    "1CAF4E5A": "Экстремальный прыжок",
    "1CAF9164": "Победить Креветку",
    "1CF3E98C": "Скольжение по-техасски",
    "1D60D82F": "Уничтожить корабль роботов",
    "1D7D1FF7": "Наверху Дома престарелых",
    "1D7D1FFA": "Достать Сквидварда",
    "1DC2C751": "Прыжки на резинке!",
    "1DE514F1": "Скольжение по водорослям",
    "1DE514F2": "Побить рекорд Морского Супермена",
    "1EF95702": "Морозный прыжок",
    "57B1799B": "Дотянуться до лопатки",
    # ViT Co broken prefix (scene-specific! 36FE8D77 has different dialogues in BC02/JF02/KF05):
    "BC01:36FE8D77": "{sound:MMBC020}{insert:mermaidman_name_text}Вокруг ещё полно злобных роботов, мальчик! Избавься от них всех, и тогда сможешь получить Золотую Лопатку!{page_break}А то и две... или три... или вообще ни одной!",
    # Untranslated English strings in ViT Co:
    "1CF3E98A": "Сквозь мир снов",
    "1CF3E98B": "Всё выше и выше",
    "1CF3E98F": "Музыка в ушах слушателя",
    "1CF3E990": "Крик о мороженом",
    "1CF3E991": "Вот, держи",
    "1D5D70BB": "Скольжение под причалом",
    "1D60D830": "Поднимайся наверх, приятель",
    "1ED42807": "Прыжок веры с горки",
    "5BA19DB4": "Лодки очищены!",
    "B302:B3F0DA00": "Нажмите {i:button_exitlevel_text}, чтобы вернуться в Бикини Боттом",
    "PG12:B3F0DA00": "Нажмите {insert:button_exitlevel_text}, чтобы войти в {i:keyword}Бикини Боттом{reset:c}",
    "3CB45798": "Нажмите кнопку START",
    # PS2 / ViT Co branding -> PSP clean wording (Memory Stick without "карту памяти"):
    "93A6C17F": "PSP",
    "7A338125": "Memory Stick",
    "10031FDB": "PSP",
    "7E32A6C7": "PSP",
    "F71CC2F4": "«Губка Боб: Битва за Бикини Боттом»",
    # Memory Stick & Save/Load messages (Russian, clean PSP wording):
    "06DECE17": "Memory Stick 1",
    "186C8468": "Memory Stick 2",
    "095FFA03": "Недостаточно места на Memory Stick {var:BadCard}.{n}{i:ps2_save_size}.{n}{n}Вы хотите начать игру?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}Нет{n}{i:button_picture_01}Да",
    "GL02:095FFA03": "Недостаточно места на Memory Stick {var:BadCard}.{n}{i:ps2_save_size}. ({c=ffdc141a}Доступно {var:BadCardAvailable} КБ.{~:c}){n}{n}Вы хотите начать игру?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}Нет{n}{i:button_picture_01}Да",
    "GY03:095FFA03": "Недостаточно места на Memory Stick {var:BadCard}.{n}{i:ps2_save_size}. ({c=ffdc141a}Доступно {var:BadCardAvailable} КБ.{~:c}){n}{n}Вы хотите начать игру?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}Нет{n}{i:button_picture_01}Да",
    "12458879": "{red=.3}{blue=0}{green=0}Автосохранение...{~:c}{n}{n}Не извлекайте Memory Stick и не выключайте PSP.",
    "15BAB430": "Управление PSP не обнаружено.{n}Проверьте кнопки PSP и нажмите {i:ui_accept} для продолжения.",
    "176D0414": "Управление PSP не обнаружено.{n}Проверьте кнопки PSP и нажмите {i:ui_accept} для продолжения.",
    "1D743076": "Внимание: {var:MCAccessType}...{n}Не извлекайте Memory Stick и не выключайте PSP.",
    "32BA1673": "Нет сохранений {i:game_name} на Memory Stick {var:BadCard}",
    "3A7E1867": "Memory Stick не вставлена. {i:ps2_save_size}. Вы хотите начать игру?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}Нет{n}{i:button_picture_01}Да",
    "3EDB7748": "{i:keyword}Ошибка автосохранения!{~:c}{n}Недостаточно места на Memory Stick. {i:ps2_save_text}. Функция {i:autosave} {i:keyword}выключена{~:c}. {i:blacktext}Чтобы снова включить {i:autosave}, откройте {red=0}{blue=0}{green=0.2}Настройки{~:c} в меню {red=0}{blue=0}{green=0.2}Паузы{~:c} и сохраните игру.{n}{i:ui_accept} — Продолжить без сохранения.",
    "518A80F6": "{c=ffff0000}Ошибка загрузки!{~:c}{n}Не удалось загрузить данные!{n}Проверьте Memory Stick и попробуйте снова.",
    "59A30053": "{i:keyword}Ошибка автосохранения!{~:c}{n}Memory Stick была {i:keyword}извлечена{~:c}. Функция {i:autosave} {i:keyword}выключена{~:c}. {i:blacktext}Чтобы снова включить {i:autosave}, откройте {red=0}{blue=0}{green=0.2}Настройки{~:c} в меню {red=0}{blue=0}{green=0.2}Паузы{~:c} и сохраните игру.{n}{i:ui_accept} — Продолжить без сохранения.",
    "5FAB3CCC": "Вставьте Memory Stick.",
    "653A7A0A": "Сохранения не найдены. Вставьте Memory Stick.",
    "70E97F8A": "{i:keyword}Ошибка автосохранения!{~:c}{n}Memory Stick была {i:keyword}заменена{~:c}. Функция {i:autosave} {i:keyword}выключена{~:c}. {i:blacktext}Чтобы снова включить {i:autosave}, откройте {red=0}{blue=0}{green=0.2}Настройки{~:c} в меню {red=0}{blue=0}{green=0.2}Паузы{~:c} и сохраните игру.{n}{i:ui_accept} — Продолжить без сохранения.",
    "73C65CD7": "Внимание: {var:MCAccessType}...{n}Не извлекайте Memory Stick и не выключайте PSP.",
    "99835C9D": "Настройте экран аналоговым стиком или кнопками направления.",
    "9B02BB22": "Memory Stick не найдена. Пожалуйста, вставьте Memory Stick.",
    "A06CC5D9": "Memory Stick не отформатирована.{n}{n}Хотите выполнить форматирование?",
    "A6850CAC": "В игре используется автосохранение. Во время игры не извлекайте Memory Stick и не выключайте PSP.{n}{n}Создать файл сохранения для записи прогресса?",
    "A97ED58C": "{c=ffff0000}Ошибка форматирования!{~:c}{n}Не удалось отформатировать Memory Stick!{n}Проверьте Memory Stick и попробуйте снова. {i:ui_accept} — Продолжить.",
    "AF3EA01C": "Настройте экран аналоговым стиком или кнопками направления.",
    "B3B061A4": "Недостаточно места на Memory Stick. Для сохранения нужно минимум {i:keyword}{var:SpaceNeeded} КБ{~:c}. Для всех трёх сохранений может потребоваться до {i:keyword}{var:MCPS2MaxSpace} КБ{~:c}.",
    "B6C8B323": "{c=ffff0000}Ошибка загрузки!{~:c}{n}Не удалось загрузить данные!{n}Проверьте Memory Stick и попробуйте снова.",
    "BA1C40DB": "Создать файл сохранения для записи прогресса?{n}{n}(В игре используется автосохранение. Во время игры не извлекайте Memory Stick и не выключайте PSP.)",
    "D23C0AC5": "Внимание: {var:MCAccessType}...{n}Не извлекайте Memory Stick и не выключайте PSP.",
    "D44ABFBC": "На Memory Stick не найдено файлов сохранения.",
    "DFCAEEF5": "Управление PSP не отвечает. Проверьте PSP, чтобы продолжить игру.",
    "E2A29B76": "Внимание: {var:MCAccessType}...{n}Не извлекайте Memory Stick и не выключайте PSP.",
    "E4650EF2": "{i:keyword}Ошибка автосохранения!{~:c}{n}Memory Stick {i:keyword}не отформатирована{~:c}. Функция {i:autosave} {i:keyword}выключена{~:c}. {i:blacktext}Чтобы снова включить {i:autosave}, откройте {red=0}{blue=0}{green=0.2}Настройки{~:c} в меню {red=0}{blue=0}{green=0.2}Паузы{~:c} и сохраните игру.{n}{i:ui_accept} — Продолжить без сохранения.",
    "DF7C1507": "Для сохранения данных нужно минимум {c=ff00d244}{var:MCPS2MinSpace} КБ{~:c}. Для всех трёх сохранений может потребоваться до {c=ff00d244}{var:MCPS2MaxSpace} КБ{~:c}.",
    "DF9D5587": "Для сохранения данных нужно минимум {i:keyword}{var:MCPS2MinSpace} КБ{~:c}. Для всех трёх сохранений может потребоваться до {i:keyword}{var:MCPS2MaxSpace} КБ{~:c}.",
    "E4FC4F89": "{c=ffff0000}Ошибка сохранения!{~:c}{n}Не удалось сохранить данные!{n}Проверьте Memory Stick и попробуйте снова.",
    "E839AAE4": "Вы точно хотите отформатировать Memory Stick?",
    "EB394F28": "Memory Stick не найдена. Пожалуйста, вставьте Memory Stick.",
    "EE2BEEF5": "Вы точно хотите отформатировать Memory Stick? Нажмите {i:ui_accept} для подтверждения.",
    # Original 4 bonus movie titles (no pirated Russian cartoon episodes):
    "22A5191A": "Волшебные покровители: Нарушая правила",
    "22A5191B": "Так и сила Джуджу",
    "22A5191C": "Джимми Нейтрон: Реактивное слияние",
    "22A5191D": "Превью DVD/VHS Paramount",
    # R1 prompts -> PSP R button:
    "24F24873": "R — Выйти наружу",
    "3A370C49": "R — Идти к причалу",
    "40915B86": "R — Выйти наружу",
    "4E1D48AB": "R — Войти в Пещеру Моллюска",
    "5227D90F": "R — Выйти наружу",
    "59935FF2": "R — Выйти наружу",
    "69E3587E": "R — Выйти наружу",
    "6FEA00E8": "R — Войти в спальню",
    "D08CABEC": "R — Войти в гостиную",
    "D1311A62": "R — Выйти наружу",
    "D177C73F": "R — Идти на площадку",
    "E8F2965B": "R — Войти на чердак",
    "F98BB0A6": "R — Перейти ко входу",
    # Remaining 51+ ViT Co 4-byte slot overflows & truncations repaired completely:
    "BB02:55581C74": "{i:keyword}Напоминание:{reset:c} чтобы перелететь широкие провалы, используйте скольжение на лассо, а затем качели на лассо.",
    "BB02:574ACA60": "{i:keyword}Напоминание:{reset:c} Сэнди может скользить по склонам так же, как и СпанчБоб.",
    "BB03:2FDBA839": "Вы готовы, дети?{page_break}На старт...{page_break}Вперёд!!!",
    "DB04:2FDBA839": "Вы готовы, дети?{page_break}На старт...{page_break}Вперёд!!!",
    "HB05:2FDBA839": "{teleport}Вы готовы, дети?{page_break}На старт...{page_break}Вперёд!!!",
    "HB07:2FDBA839": "Вы готовы, дети?{page_break}На старт...{page_break}Вперёд!!!",
    "BC01:74E794F5": "Используйте {i:keyword}шар-боулинг{reset:c}, чтобы вращать {i:keyword}колесо{reset:c}. Бейте по одной стороне лопасти, чтобы оно повернулось.",
    "BC02:03A7AC42": "Вам нужно 2300 блестяшек, чтобы накормить моллюска.",
    "DB01:03A7AC41": "Вам нужно 1000 блестяшек, чтобы накормить моллюска.",
    "DB01:03A7AC42": "Вам нужно 1000 блестяшек, чтобы накормить моллюска.",
    "DB01:03A7AC43": "Вам нужно 1000 блестяшек, чтобы накормить моллюска.",
    "BC02:4E18ABCD": "{sound:BBBC028}{insert:barnacleboy_name_text}Где бы теперь достать немного соли для ванн?",
    "DB02:49556BBF": "{sound:SBG01120_a;speaker=pc}{insert:spongebob_name_text}Привет, Планктон.{page_break}{sound:PLG006}{insert:plankton_name_text}СпанчБоб, мой лучший (и единственный) слуга.",
    "DB02:63C26EEC": "{sound:PLDB02007}{insert:plankton_name_text}Никто не любит тех, кто сдаётся. Поэтому все меня и ненавидят. Попробуй ещё раз.",
    "GL01:8C07FD9B": "Вам нужно 2200 блестяшек, чтобы накормить моллюска и бросить вызов драконам.",
    "GL01:A37F14EA": "{sound:BUBGL006}{insert:bubble_buddy_name_text}Отличная работа, СпанчБоб.",
    "GL01:DB7C5596": "{sound:BUBGL006}{insert:bubble_buddy_name_text}Отличная работа, СпанчБоб.",
    "HB01:0911F1A3": "Возвращайся, когда будешь готов к обмену.",
    "HB01:2A40D669": "Вам нужно 30 {i:keyword}золотых лопаток{reset:c} для входа на Песчаную гору.",
    "HB01:652F5C7F": "Вам нужно 10 золотых лопаток, чтобы открыть эти ворота.",
    "HB01:7D4864FE": "Вам нужно 40 {i:keyword}золотых лопаток{reset:c} для входа в эту область.",
    "HB01:81C4198B": "Вам нужно 15 {i:keyword}золотых лопаток{reset:c} для входа в эту область.",
    "HB01:9B08F23E": "Вам нужно 75 {i:keyword}золотых лопаток{reset:c} для входа в эту область.",
    "JF01:AA2DB217": "{sound:Happy001_a}{signal:1}{insert:gary_name_text}Мяу.{teleport}{page_break}{signal:2}{sound:SBJF01009_b;speaker=pc}{insert:spongebob_name_text}Правильно говоришь, Гэри!",
    "JF02:57324E66": "Патрик также может использовать {i:keyword}фрукты{reset:c}, чтобы побеждать роботов.",
    "JF03:71DB8325": "{sound:MKJF003}{insert:mrkrabs_name_text}Чего же ты ждёшь, мальчик? Достань этого {i:keyword}короля медуз{reset:c}!{page_break}{sound:SBJF01025;speaker=pc}{insert:spongebob_name_text}Есть, сэр!",
    "JF03:8C07FD9B": "Вам нужно 2000 блестяшек, чтобы накормить моллюска и открыть ворота.",
    "JF04:27B1098B": "{sound:LLJF003}{insert:larry_name_text}Видишь, ничего сложного. Ты сможешь всё, если приложишь ум и силу!",
    "JF04:EBADEF10": "{sound:LLJF003}{insert:larry_name_text}Видишь, ничего сложного. Ты сможешь всё, если приложишь ум и силу!",
    "JF04:99A69087": "Я сказал, убирайся.",
    "JF04:A37F14EA": "{sound:BUBJF003}{insert:bubble_buddy_name_text}Отличная работа, маленький жёлтый друг.",
    "JF04:DB7C5596": "{sound:BUBJF003}{insert:bubble_buddy_name_text}Отличная работа, маленький жёлтый друг.",
    "KF02:B738D4A1": "{sound:PSKF02006;speaker=pc}{insert:patrick_name_text}Простите, я ещё не разбил все 3 {i:keyword}ящика{reset:c}, Мр. Крабс.{pb}{sound:MKKF003}{insert:mrkrabs_name_text}Уверен, найдёшь, сынок. Но время — деньги, так что хватит тратить мои деньги!",
    "KF05:0E8E52B4": "Вы победили!{n}Вернитесь к Морскому Супермену за наградой.",
    "KF05:AF1FF3CC": "Вы проиграли.{n}Попробуйте снова.",
    "RB01:AF1FF3CC": "Слишком медленно.{n}Попробуйте снова.",
    "SM02:AF1FF3CC": "Вы проиграли.{n}Попробуйте снова.",
    "SM03:AF1FF3CC": "Вы проиграли.{n}Попробуйте снова.",
    "SM04:AF1FF3CC": "Вы проиграли.{n}Попробуйте снова.",
    "SM01:F44EFC3C": "{sound:SCGB01101B;speaker=pc}{insert:sandy_name_text}Приветик, Сквидвард.{page_break}{sound:SQG011}{insert:squidward_name_text}Ну почему у меня не может быть выходного?!",
    # Truncated MNU4 / pause task / level / options labels:
    "1CD2E41A": "Вы можете использовать этот телепорт, когда откроете обе коробки.",
    "1EF95704": "Победить роботов: холм Гуппи",
    "1EF95706": "Победить роботов: холм Камбалы",
    "1EF95708": "Победить роботов: Песчаная гора",
    "57B02A6F": "Достать Сквидварда",
    "57B06D75": "Прыжки на резинке!",
    "57B0B07E": "Изучить приёмы Сэнди",
    "57B0B083": "Экстремальный прыжок",
    "57B0F38C": "Скольжение под причалом",
    "57B1BCA8": "Победить Креветку",
    "57B1FFAA": "Морозный прыжок",
    "57B1FFAC": "Победить роботов: холм Гуппи",
    "57B1FFAE": "Победить роботов: холм Камбалы",
    "57B1FFB0": "Победить роботов: Песчаная гора",
    "57D23503": "Скольжение по водорослям",
    "57D23504": "Рекорд Морского Супермена",
    "57D2780B": "Уничтожить корабль роботов",
    "57D2BB11": "Скольжение по-техасски",
    "6537C395": "Громкость{n}звуков",
    "6A8C8FF2": "Лаборатория Чам Бакет",
    "6C9F13F3": "Настройка{n}экрана",
    "EA29C22D": "Громкость{n}музыки",
    "B1A3D0F0": "Мир Перчаток",
    "1DC2C753": "Дилемма Патрика",
    "GY03:01ECF70F": "Не удалось выполнить задание.",
    "E1AE13A0": "Очень нестабильное существо. Остерегайтесь его вонючего дыхания. Любит жевать игрушки, прохожих и мимов.",
    "BOOT:316C88C2": "{i:text_button_grey_01} {c*80808080}Нырок{~:c}  {i:button_bungee_exit} Выход",
    "BOOT:B94BBB4A": "{i:button_bungee_dive} Нырок  {i:button_bungee_exit} Выход",
    # Mixed Cyrillic/Latin & pirate errors & missing formatting tags:
    "5702EB38": "{signal:1}Чтобы узнать достижения СпанчБоба на уровне, нажмите кнопку {i:keyword}START{reset:color}. В режиме {i:keyword}Паузы{reset:color} нажимайте вверх или вниз, чтобы посмотреть прогресс по уровням. Влево или вправо показывают подсказки о каждой {i:keyword}золотой лопатке{reset:color}. Нажав кнопку {insert:button_continue_text} на подсказке, СпанчБоб может взять такси прямо туда из любого места игры.",
    "C742C5F3": "Выполнить задание 1.",
    "C742C5F4": "Выполнить задание 2.",
    "C742C5F5": "Выполнить задание 3.",
    "C742C5F6": "Выполнить задание 4.",
    "C742C5F7": "Выполнить задание 5.",
    "C742C5F8": "Выполнить задание 6.",
    "C742C5F9": "Выполнить задание 7.",
    "C742C5FA": "Выполнить задание 8.",
    "D465C574": "Выполнить задание 1.",
    "D465C575": "Выполнить задание 2.",
    "D465C576": "Выполнить задание 3.",
    "D465C577": "Выполнить задание 4.",
    "D465C578": "Выполнить задание 5.",
    "D465C579": "Выполнить задание 6.",
    "D465C57A": "Выполнить задание 7.",
    "D465C57B": "Выполнить задание 8.",
    "0C47B8FF": "СпанчБоб должен уметь надувать пузыри, чтобы сыграть в {i:keyword}скибол{reset:c}.",
    "0D6D43E4": "{signal:2}{teleport}{sound:MKHB001_b}{i:mrkrabs_name_text}СпанчБоб, из-за этих роботов Красти Краб теряет деньги, как тонущий корабль. А если не будет Красти Краб, то не будет и работы для тебя!{page_break}{signal:3}{sound:SBHB001;speaker=pc}{insert:spongebob_name_text}Не-не-не будет работы?{page_break}{signal:4}{sound:MKHB002}{i:mrkrabs_name_text}Но потому, что ты такой доверчивый, я помогу тебе и получу с этого небольшую прибыль. У меня есть несколько {i:keyword}золотых лопаток{reset:c}, которые я могу обменять на блестяшки.{page_break}{signal:3}{sound:SBHB002;speaker=pc}{insert:spongebob_name_text}Обменяете?!{page_break}{signal:4}{sound:MKHB003}{i:mrkrabs_name_text}Конечно, для этого и нужны хозяева! Тем более, эти блестяшки стоят кучу денег!",
    "1689833B": "{signal:1}{sound:BUBGL001}{insert:bubble_buddy_name_text}СпанчБоб, я слышал, ты собираешь {i:keyword}золотые лопатки{reset:c}.{teleport}{page_break}{signal:2}{sound:SBGL007;speaker=pc}{insert:spongebob_name_text}Да, Бабл-Бадди. Ты не видел ни одной?{page_break}{signal:3}{sound:BUBGL002}{insert:bubble_buddy_name_text}Почему же, мы тут строили песчаные замки, и кто-то оставил {i:keyword}золотую лопатку{reset:c} на самой верхушке.{wait:3;prompt}{signal:7}{wait:1.1;prompt}{signal:8}{page_break}{signal:4}{sound:SBGL008_b;speaker=pc}{insert:spongebob_name_text}Если бы у меня был замок, я бы назвал его Бургерград III, и каждый понедельник там была бы распродажа выпечки.{page_break}{signal:5}{sound:BUBGL003}{insert:bubble_buddy_name_text}Э-э-э... А {i:keyword}золотая лопатка{reset:c}?{page_break}{signal:2}{sound:SBGL009;speaker=pc}{insert:spongebob_name_text}А, наверху песчаного замка! Точно! Её будет легко достать.{page_break}{signal:5}{sound:BUBGL004_c}{insert:bubble_buddy_name_text}Что ж, посмотри сам.{signal:6;need}",
    "43934205": "Это {i:keyword}автобусная остановка{reset:c}. Здесь можно переключаться между СпанчБобом и Патриком на {i:keyword}автобусных остановках{reset:c}.",
    "5A1C1F6D": "{signal:0}{teleport}{sound:sbhb01012;speaker=pc}{i:spongebob_name_text}Прости, Планктон, но лаборатория {i:keyword}Чам Бакет{reset:c} закрыта. Даже не знаю, соберу ли я достаточно {i:keyword}золотых лопаток{reset:c}, чтобы попасть туда!{page_break}{signal:1}{signal:3}{sound:PLN013}{i:plankton_name_text}Да, это система безопасности {i:keyword}Чам Бакет{reset:c}. Я сам её сделал — моя гордость. Она должна была не впускать толпы немытых. Но я не думал, что останусь снаружи.{signal:4}{page_break}{signal:2}{sound:sbhb01013;speaker=pc}{i:spongebob_name_text}И что теперь делать, Планктон?{page_break}{signal:1}{sound:PLN014}{i:plankton_name_text}Мы (в смысле «ты») должны найти эти {i:keyword}золотые лопатки{reset:c}! Иначе я никогда не вернусь в {i:keyword}Чам Бакет{reset:c} и не верну контроль над роботами.{page_break}{signal:2}{sound:sbhb01014;speaker=pc}{i:spongebob_name_text}Что ты сказал?{page_break}{signal:1}{sound:PLN015}{i:plankton_name_text}Ой, э-э-э, я сказал «вернуться в {i:keyword}Чам Бакет{reset:c} и помыть все кастрюли»? Да.{page_break}{signal:2}{signal:13}{turn on VILLAGER_NPC_09}{sound:sbhb01015;speaker=pc}{i:spongebob_name_text}Хм, что-то здесь нечисто.",
    "72DA2702": "Когда СпанчБоб коснётся этого мяча,{n}он превратится в {i:keyword}спанч-мяч{reset:c}.{page_break}В образе {i:keyword}спанч-мяча{reset:c} можно быстро катиться,{n}но нельзя делать ничего другого.{page_break}Если вы получите урон или нажмёте любую кнопку, то вернётесь в обычную форму.",
    "810DF218": "Если применить {i:keyword}удар пузыря{reset:c} на этом {i:keyword}трамплине{reset:c},{n}вы прыгнете выше обычного.",
    "949DBE6F": "СпанчБоб может {i:keyword}запрыгивать{reset:c} на стены, когда появляется этот знак. {i:keyword}Прыгните{reset:c} к стене и нажмите {i:button_jump_text}, чтобы снова {i:keyword}прыгнуть{reset:c}.",
    "AA8E8198": "{signal:1}СпанчБоб может видеть свою статистику, нажав кнопку {insert:button_status_text}. Число вверху справа показывает количество {i:keyword}блестяшек{reset:color}. Вверху в центре — {i:keyword}золотые лопатки{reset:color}. Внизу справа — {n}{i:keyword}потерянные носки Патрика{reset:color}. Вверху слева — количество {i:keyword}труселей{reset:color} СпанчБоба.",
    "AAA44214": "{c=ff646464}{~:c}< > Изменить",
    "E464A59D": "{c=ff646464}{~:c}< > Изменить",
    "AFD89E4A": "{teleport}{signal:1}{signal:8}{signal:7;need}{sound:MCBC009}{insert:mermalair_name_text}Я восстановила управление системой безопасности. Вот награда, как и обещала. {pb}{sound:MCBC006}{insert:mermalair_name_text}{signal:10}Ты нажал {n}все кнопки безопасности. Теперь нажми {i:keyword}главную кнопку выключения{reset:c}{signal:11;need}.",
    "B056F3DA": "{signal:0}Это {i:keyword}крюк для прыжка на резинке{reset:c}. СпанчБоб может прыгать на нём.{page_break}{signal:1}Чтобы зацепиться за {i:keyword}крюк для резинки{reset:c}, просто прыгните к нему.{page_break}{signal:2}Чтобы нырнуть вниз, нажмите {i:button_bungee_dive}.{page_break}Чтобы слезть с {i:keyword}резинки{reset:c}, нажмите {i:button_bungee_exit}.",
    "CECAEBB5": "{w*1.5}{h*1.5}{n}Пауза{n}",
    "E4CB0DF5": "{i:button_camtoggle_text} управляет {i:keyword}камерой{reset:color}. Двигайте {i:button_camtoggle_text} вправо, чтобы повернуть{n}её вправо от СпанчБоба. Влево — повернуть {i:keyword}камеру{reset:color} влево. Вверх — посмотреть вниз. Вниз — посмотреть вверх. Попробуйте. Нажмите кнопку {insert:button_continue_text}, когда будете готовы.",
    "GL01:E58D5BC0": "{signal:1}{teleport}{sound:MPGL001}{insert:mrspuff_name_text}О нет!{page_break}{signal:2}{insert:mrspuff_name_text}{i:keyword}Воздушные шары{reset:c} детей передули — они уносят их вверх.{wait:2;prompt}{signal:9}{wait:2;prompt}{signal:10}{wait:2;prompt}{signal:11}{wait:2.5;prompt}{signal:12}{page_break}{signal:3}{sound:SBGL005;speaker=pc}{insert:spongebob_name_text}Не знаю, Мс. Пафф, по-моему, им весело.{page_break}{signal:4}{sound:MPGL002}{insert:mrspuff_name_text}Да уж. Слишком весело.{page_break}{sound:MPGL003}{insert:mrspuff_name_text}Ты спасёшь детей, лопнув каждый {i:keyword}воздушный шар{reset:c} ударом пузыря.{page_break}{sound:MPGL004}{insert:mrspuff_name_text}Лопни все {i:keyword}шары{reset:c} и приходи ко мне за наградой.{page_break}{signal:5}{sound:SBGL006;speaker=pc}{insert:spongebob_name_text}Сделаю, Мс. Пафф.{signal:8;need}",
    "F6BD1BA9": "Патрик может запрыгнуть на {i:keyword}фрукт{reset:c}, чтобы забраться выше. {i:keyword}Фрукты{reset:c} можно складывать, бросая один {i:keyword}фрукт{reset:c} на другой {i:keyword}фрукт{reset:c}. Это позволит Патрику залезть ещё выше.",
    "F786909B": "Сэнди может {i:keyword}бить{reset:c} кнопкой {insert:button_chopattack_text}.{page_break}Если вы {i:keyword}ударите{reset:c} в воздухе,{n}получится {i:keyword}удар ногой{reset:c}.",
    "BB01:E58D5BC0": "{signal:1}{teleport}{sound:MPBB001_b}{insert:mrspuff_name_text}СпанчБоб! Роботы разрушают центр Бикини Боттом. Нам нужно эвакуироваться.{page_break}{signal:2}{sound:SBBB0002;speaker=pc}{insert:spongebob_name_text}Хорошо, но понадобится время, чтобы всё здесь отмыть.{page_break}{signal:3}{sound:MPBB002}{insert:mrspuff_name_text}Не «смываться», а «эвакуироваться»! Мы должны всех спасти!{page_break}{signal:2}{sound:SBBB0003;speaker=pc}{insert:spongebob_name_text}Может, просто посадим всех в лодкомобили?{page_break}{signal:3}{sound:MPBB003}{insert:mrspuff_name_text}Это бесполезно.{page_break}{signal:2}{sound:SBBB0004_a;speaker=pc}{insert:spongebob_name_text}Почему?{page_break}{signal:4}{sound:MPBB004}{insert:mrspuff_name_text}Роботы забрали все {i:keyword}штурвалы{reset:c}.{wait:3;prompt}{signal:8}{page_break}{signal:2}{sound:SBBB0005;speaker=pc}{insert:spongebob_name_text}Тогда, может, просто ехать прямо?{page_break}{signal:3}{sound:MPBB005}{insert:mrspuff_name_text}Нет, здесь слишком много поворотов!{page_break}{signal:6}{sound:SBBB0006;speaker=pc}{insert:spongebob_name_text}Вот злодеи! Они всё продумали! Не бойтесь, Мс. Пафф, я верну все {i:keyword}штурвалы{reset:c}!{page_break}{signal:4}{sound:MPBB006}{insert:mrspuff_name_text}СпанчБоб, если ты участвуешь, я всегда боюсь. Но если справишься — получишь {i:keyword}золотую лопатку{reset:c}.{page_break}{signal:2}{sound:SBBB0007;speaker=pc}{insert:spongebob_name_text}А можно лучше водительские права?{page_break}{signal:3}{sound:MPBB007}{insert:mrspuff_name_text}Неплохая попытка.{signal:7;need}",
    "JF01:864B16C8": "{signal:1}{sound:SQJF012001_c}{insert:squidward_name_text}О-о-ох!!!{teleport}{page_break}{signal:2}{sound:SBJF01001;speaker=pc}{insert:spongebob_name_text}Сквидвард, ты в порядке?{page_break}{signal:4}{sound:SQJF012002}{insert:squidward_name_text}Нет, не в порядке, пустая башка! Разве не видно?{page_break}{signal:3}{sound:SBJF01002;speaker=pc}{insert:spongebob_name_text}Ну, у тебя слишком большой нос. Больше обычного, хотя он и так немаленький. И ты липкий. И, о ужас — ты лысый!{page_break}{signal:5}{sound:SQJF012003}{insert:squidward_name_text}Я всегда был лысым! А теперь ещё и ужален!{page_break}{signal:3}{sound:SBJF01003;speaker=pc}{insert:spongebob_name_text}Согласно справочнику ловца медуз, помогает толстый слой {i:keyword}желе короля медуз{reset:c}. К-к-короля м-м-медуз...{signal:6}{page_break}{signal:5}{signal:9}{sound:SQJF012004_b}{insert:squidward_name_text}Что ж, беги на гору Спорк и сгинь под щупальцами {i:keyword}короля медуз{reset:c}. Хе-хе-хе, ай! А я побуду здесь, корчась от боли.{signal:1}{page_break}{signal:2}{sound:SBJF01004;speaker=pc;anim=3}{insert:spongebob_name_text}Не волнуйся, Сквидвард, я принесу {i:keyword}желе короля медуз{reset:c}, и ты намажешься им с ног до головы!{signal:8;need}",
    "DB02:22D5CD16": "{signal:19;need}{signal:0}{signal:1}{teleport}{sound:PLDB02001}{insert:plankton_name_text}Кто вообще устраивает испытания в собственном сне?{page_break}{signal:3}{sound:SCDB02004;speaker=pc}{insert:sandy_name_text}Белки. Мы такие суровые.{page_break}{signal:2}{sound:PLDB02002}{insert:plankton_name_text}О, тебе понадобится немало сноровки, чтобы пройти эти крюки.{wait:2;prompt}{signal:4}{wait:1;prompt}{signal:5}{wait:5;prompt}{signal:4}{wait:1;prompt}{signal:6}{page_break}{signal:3}{sound:SCDB02005;speaker=pc}{insert:sandy_name_text}Да я пройду это во сне.{page_break}{signal:7}{sound:PLDB02003}{insert:plankton_name_text}Ты и так спишь.{page_break}{signal:8}{sound:SCDB02006;speaker=pc}{insert:sandy_name_text}Я же говорю — во сне.{page_break}{signal:2}{sound:PLDB02004}{insert:plankton_name_text}Что ж, если доберёшься достаточно далеко, тебя ждёт {i:keyword}золотая лопатка{reset:c}.{page_break}{signal:3}{sound:SCDB02007;speaker=pc}{insert:sandy_name_text}Я пронесусь так быстро, что голова закружится быстрее рогатой жабы на карусели.{page_break}{signal:2}{sound:PLDB02005}{insert:plankton_name_text}Ну почему мне не могут просто сниться обычные сны о мировом господстве?",
    "BC04:1C9F31C2": "{sound:MKBC007_b}{i:mrkrabs_name_text}Отлично, СпанчБоб. Как насчёт отдать старине Крабсу это золотишко? Я дам тебе повышение!{pb}{sound:SBBC020;speaker=pc}{i:spongebob_name_text}Повышение?!{pb}{sound:MKBC008_a}{i:mrkrabs_name_text}Ага. Целых 10 лишних секунд к обеденному перерыву.{pb}{sound:SBBC021;speaker=pc}{i:spongebob_name_text}Ого! Целых 20 секунд перерыва! Заманчиво, Мр. Крабс, но не могу. Мне нужна каждая {i:keyword}золотая лопатка{reset:c}.{pb}{sound:MKBC009_b}{i:mrkrabs_name_text}Понимаю, мальчик. Тогда я вычту 30 секунд из твоего перерыва.{pb}{sound:SBBC022;speaker=pc}{i:spongebob_name_text}Ого! Значит, у меня минус 20 секунд перерыва! Спасибо, Мр. Крабс!",
    "HB04:80AA3F64": "{signal:7}{teleport}{sound:SBHB020;speaker=pc}{i:spongebob_name_text}Эй, Патрик. Классный носок.{page_break}{sound:PSHB04001}{i:patrick_name_text}{signal:2}Какой носок?{page_break}{signal:4}{signal:6;need}{sound:SBHB027;speaker=pc}{i:spongebob_name_text}Тот, что у тебя на голове.{page_break}{signal:8}{sound:PSHB04002}{i:patrick_name_text}А, этот. Он потерялся.{page_break}{signal:4}{sound:SBHB021;speaker=pc}{i:spongebob_name_text}Если этот потерялся, то где другие носки?{page_break}{signal:2}{sound:PSHB04003}{i:patrick_name_text}Они ещё сильнее потерялись. Роботы украли всю мою коллекцию носков. Помоги вернуть их.{page_break}{signal:4}{sound:SBHB022;speaker=pc}{i:spongebob_name_text}Конечно, Патрик, для чего же ещё лучшие друзья?{page_break}{signal:3}{sound:PSHB04004}{i:patrick_name_text}Отлично, за каждые 8 носков дам тебе золотую пипетку для индейки.{page_break}{signal:4}{sound:SBHB023;speaker=pc}{i:spongebob_name_text}В смысле «лопатку?»{page_break}{signal:2}{sound:PSHB04005}{i:patrick_name_text}Будь здоров.{signal:0;need}",
    "RB03:22D5CD16": "{signal:19;need}{signal:6}{sound:SCRB03006;speaker=pc}{i:sandy_name_text}{teleport}Планктон, лучше не создавай проблем!{page_break}{signal:7}{sound:PLRB03001}{i:plankton_name_text}Да ну, я просто хочу помочь. Помочь вам всем преклониться пред моей силой.{page_break}{signal:8}{sound:SCRB03007;speaker=pc}{i:sandy_name_text}Что ты сказал?{page_break}{signal:7}{sound:PLRB03002}{i:plankton_name_text}Да это я так. Видишь вон те {i:keyword}лазеры{reset:c}?{wait:3;prompt}{signal:10}{wait:2.5;prompt}{signal:11}{wait:2.5;prompt}{signal:12}{wait:2.5;prompt}{signal:9}{page_break}{signal:8}{sound:SCRB03008;speaker=pc}{i:sandy_name_text}Ты имеешь в виду те смешные стиральные машины?{page_break}{signal:7}{sound:PLRB03003}{i:plankton_name_text}Как твоим мозгам угодно. Ты должна включить каждый из них, чтобы перейти последнюю часть рва полнейшей темноты.{page_break}{signal:8}{sound:SCRB03009;speaker=pc}{i:sandy_name_text}Тебе же лучше, чтобы это не было ловушкой.",
    "87866EA3": "{signal:7}{teleport}{sound:SBHB020;speaker=pc}{i:spongebob_name_text}Эй, Патрик. Классный {i:keyword}носок{reset:c}.{page_break}{sound:PSHB04001;speaker=PATRICK_NPC_01}{i:patrick_name2_text}{signal:2}Какой {i:keyword}носок{reset:c}?{page_break}{signal:4}{signal:6;need}{sound:SBHB041;speaker=pc}{i:spongebob_name_text}Тот, на котором ты стоишь.{page_break}{signal:10}{signal:2}{sound:PSHB04002;speaker=PATRICK_NPC_01}{i:patrick_name2_text}А, этот. Он потерялся.{page_break}{signal:4}{sound:SBHB021;speaker=pc}{i:spongebob_name_text}Если этот потерялся, то где другие {i:keyword}носки{reset:c}?{page_break}{signal:2}{sound:PSHB04003;speaker=PATRICK_NPC_01}{i:patrick_name2_text}Они ещё сильнее потерялись. Роботы украли всю мою коллекцию {i:keyword}носков{reset:c}. Помоги вернуть их.{page_break}{signal:4}{sound:SBHB022;speaker=pc}{i:spongebob_name_text}Конечно, Патрик, для чего же ещё лучшие друзья?{page_break}{signal:3}{sound:PSHB04004;speaker=PATRICK_NPC_01}{i:patrick_name2_text}Отлично, за каждые 10 {i:keyword}носков{reset:c} дам тебе золотую пипетку для индейки.{page_break}{signal:4}{sound:SBHB023;speaker=pc}{i:spongebob_name_text}В смысле «{i:keyword}лопатку{reset:c}»?{page_break}{signal:2}{sound:PSHB04005;speaker=PATRICK_NPC_01}{i:patrick_name2_text}Будь здоров.",
}

# English PSP overrides (applied when language is set to ENGLISH, replacing all PS2/Memory Card/DUALSHOCK/R1 strings).
# Vibration Mode strings are intentionally untouched per user preference.
EN_PSP_OVERRIDES: dict[str, str] = {
    # Macros / branding:
    "93A6C17F": "PSP",
    "7A338125": "Memory Stick",
    "10031FDB": "PSP",
    "7E32A6C7": "PSP",
    # Memory Stick & Save/Load screens:
    "06DECE17": "Memory Stick 1",
    "186C8468": "Memory Stick 2",
    "095FFA03": "There is not enough space on Memory Stick {var:BadCard}.{n}{i:ps2_save_size}. {n}{n}Do you wish to start?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}No{n}{i:button_picture_01}Yes",
    "GL02:095FFA03": "There is not enough space on Memory Stick {var:BadCard}.{n}{i:ps2_save_size}. ({c=ffdc141a}{var:BadCardAvailable} KB{~:c} is available.){n}{n}Do you wish to start?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}No{n}{i:button_picture_01}Yes",
    "GY03:095FFA03": "There is not enough space on Memory Stick {var:BadCard}.{n}{i:ps2_save_size}. ({c=ffdc141a}{var:BadCardAvailable} KB{~:c} is available.){n}{n}Do you wish to start?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}No{n}{i:button_picture_01}Yes",
    "37C3ED46": "{sound:sbhb01024;speaker=pc}{i:spongebob_name_text}Gotcha, Bubble Buddy!",
    "12458879": "{red=.3}{blue=0}{green=0}Autosaving Data...{~:c}{n}{n}Do not remove Memory Stick or reset/switch off the PSP.",
    "15BAB430": "PSP controls are not detected.{n}Please check the PSP controls, and press the {i:ui_accept} button to continue.",
    "176D0414": "PSP controls are not detected.{n}Please check the PSP controls, and press the {i:ui_accept} button to continue.",
    "1D743076": "WARNING: {var:MCAccessType}...{n}Do not remove Memory Stick or reset/switch off the PSP.",
    "32BA1673": "No {i:game_name} save data present on Memory Stick {var:BadCard}",
    "3A7E1867": "Memory Stick is not inserted. {i:ps2_save_size}. Do you want to start the game?{n}{n}{n}{n}{font=0}{w*1.5}{h*1.5}{i:button_picture_03}No{n}{i:button_picture_01}Yes",
    "3EDB7748": "{i:keyword}Data could not be autosaved correctly!{~:c}{n}There is not enough space on Memory Stick. {i:ps2_save_text}. The {i:autosave} feature has been {i:keyword}disabled{~:c}. {i:blacktext}To re-enable {i:autosave}, go to {red=0}{blue=0}{green=0.2}Options{~:c} in the {red=0}{blue=0}{green=0.2}Pause Menu{~:c} and save to a save game file.{n}Press {i:ui_accept} to continue without saving.",
    "518A80F6": "{c=ffff0000}Load failed!{~:c}{n}The data could not be loaded correctly!{n}Check Memory Stick and please try again.",
    "59A30053": "{i:keyword}Data could not be autosaved correctly!{~:c}{n}The Memory Stick has been {i:keyword}removed{~:c}. The {i:autosave} feature has been {i:keyword}disabled{~:c}. {i:blacktext}To re-enable {i:autosave}, go to {red=0}{blue=0}{green=0.2}Options{~:c} in the {red=0}{blue=0}{green=0.2}Pause Menu{~:c} and save to a save game file.{n}Press {i:ui_accept} to continue without saving.",
    "5FAB3CCC": "Insert a Memory Stick.",
    "653A7A0A": "No SpongeBob games were found. Please insert a Memory Stick.",
    "70E97F8A": "{i:keyword}Data could not be autosaved correctly!{~:c}{n}The Memory Stick has been {i:keyword}changed{~:c}. The {i:autosave} feature has been {i:keyword}disabled{~:c}. {i:blacktext}To re-enable {i:autosave}, go to {red=0}{blue=0}{green=0.2}Options{~:c} in the {red=0}{blue=0}{green=0.2}Pause Menu{~:c} and save to a save game file.{n}Press {i:ui_accept} to continue without saving.",
    "73C65CD7": "WARNING: {var:MCAccessType}...{n}Do not remove Memory Stick or reset/switch off the PSP.",
    "99835C9D": "Use the Analog Stick or directional buttons to adjust the screen.",
    "9B02BB22": "No Memory Stick was found. Please insert a Memory Stick.",
    "A06CC5D9": "The Memory Stick is unformatted.{n}{n}Do you wish to proceed with formatting?",
    "A6850CAC": "The game uses an autosave feature. While playing, do not remove Memory Stick or reset/switch off the PSP.{n}{n}Would you like to create a game file to save your progress?",
    "A97ED58C": "{c=ffff0000}Format failed!{~:c}{n}The Memory Stick could not be formatted correctly!{n}Check Memory Stick and please try again. Press {i:ui_accept} to continue.",
    "AF3EA01C": "Use the Analog Stick or directional buttons to adjust the screen.",
    "B3B061A4": "There is not enough space on Memory Stick. At least {i:keyword}{var:SpaceNeeded} KB{~:c} of free space is needed to save game data. Up to {i:keyword}{var:MCPS2MaxSpace} KB{~:c} may be needed to save all three games.",
    "B6C8B323": "{c=ffff0000}Load failed!{~:c}{n}The data could not be loaded correctly!{n}Check Memory Stick and please try again.",
    "BA1C40DB": "Would you like to create a game file to save your progress?{n}{n}(The game uses an autosave feature. While playing, do not remove Memory Stick or reset/switch off the PSP.)",
    "D23C0AC5": "WARNING: {var:MCAccessType}...{n}Do not remove Memory Stick or reset/switch off the PSP.",
    "D44ABFBC": "No game files were found on the Memory Stick.",
    "DFCAEEF5": "PSP controls are not responding. Check the PSP to continue with the game.",
    "E2A29B76": "WARNING: {var:MCAccessType}...{n}Do not remove Memory Stick or reset/switch off the PSP.",
    "E4650EF2": "{i:keyword}Data could not be autosaved correctly!{~:c}{n}The Memory Stick is {i:keyword}unformatted{~:c}. The {i:autosave} feature has been {i:keyword}disabled{~:c}. {i:blacktext}To re-enable {i:autosave}, go to {red=0}{blue=0}{green=0.2}Options{~:c} in the {red=0}{blue=0}{green=0.2}Pause Menu{~:c} and save to a save game file.{n}Press {i:ui_accept} to continue without saving.",
    "E4FC4F89": "{c=ffff0000}Save failed!{~:c}{n}The data could not be saved correctly!{n}Check Memory Stick and please try again.",
    "E839AAE4": "Are you sure you wish to format the Memory Stick?",
    "EB394F28": "No Memory Stick was found. Please insert a Memory Stick.",
    "EE2BEEF5": "Are you sure you wish to format the Memory Stick? Press {i:ui_accept} to confirm.",
    # R1 prompts -> PSP R button:
    "24F24873": "Press R to go outside",
    "3A370C49": "Press R to go to the Pier",
    "40915B86": "Press R to go outside",
    "4E1D48AB": "Press R to enter the Barnacle Cave",
    "5227D90F": "Press R to go outside",
    "59935FF2": "Press R to go back outside",
    "69E3587E": "Press R to go outside",
    "6FEA00E8": "Press R to enter bedroom",
    "D08CABEC": "Press R to enter livingroom",
    "D1311A62": "Press R to go outside",
    "D177C73F": "Press R to go to the Playground",
    "E8F2965B": "Press R to enter attic",
    "F98BB0A6": "Press R to go to the Entrance Area",
}

# Proper nouns / acronyms to preserve capitalization after converting ALL CAPS -> sentence case.
PROPER_REPLACEMENTS: list[tuple[re.Pattern[str], str]] = [
    (re.compile(r"\bспанчбоб(а|у|ом|е|ом)?\b", re.I), lambda m: "СпанчБоб" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bгубк(а|у|и|е|ой) боб(а|у|ом|е)?\b", re.I), lambda m: "Губк" + m.group(1).lower() + " Боб" + (m.group(2).lower() if m.group(2) else "")),
    (re.compile(r"\bпатрик(а|у|ом|е)?\b", re.I), lambda m: "Патрик" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bсэнди\b", re.I), lambda m: "Сэнди"),
    (re.compile(r"\bсквидвард(а|у|ом|е)?\b", re.I), lambda m: "Сквидвард" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bпланктон(а|у|ом|е)?\b", re.I), lambda m: "Планктон" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bкрабс(а|у|ом|е)?\b", re.I), lambda m: "Крабс" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bпафф\b", re.I), lambda m: "Пафф"),
    (re.compile(r"\bгэри\b", re.I), lambda m: "Гэри"),
    (re.compile(r"\bлари\b", re.I), lambda m: "Лари"),
    (re.compile(r"\bбабл-бадди\b", re.I), lambda m: "Бабл-Бадди"),
    (re.compile(r"\bочкарик(а|у|ом|е)?\b", re.I), lambda m: "Очкарик" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bморск(ой|ого|ому|им|ом) супермен(а|у|ом|е)?\b", re.I), lambda m: "Морск" + m.group(1).lower() + " Супермен" + (m.group(2).lower() if m.group(2) else "")),
    (re.compile(r"\bлетуч(ий|его|ему|им|ем) голланд(ец|ца|цу|цем|це)\b", re.I), lambda m: "Летуч" + m.group(1).lower() + " Голланд" + m.group(2).lower()),
    (re.compile(r"\bнептун(а|у|ом|е)?\b", re.I), lambda m: "Нептун" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bбикини боттом(а|у|ом|е)?\b", re.I), lambda m: "Бикини Боттом" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bкрасти[- ]краб(а|у|ом|е|с)?\b", re.I), lambda m: "Красти Краб" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bчам бакет(а|у|ом|е)?\b", re.I), lambda m: "Чам Бакет" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bлагун(а|у|ы|е|ой) гу\b", re.I), lambda m: "Лагун" + m.group(1).lower() + " Гу"),
    (re.compile(r"\bпол(я|ях|ей|ям) медуз\b", re.I), lambda m: "Пол" + m.group(1).lower() + " Медуз"),
    (re.compile(r"\bрок боттом(а|у|ом|е)?\b", re.I), lambda m: "Рок Боттом" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bкелп форест(а|у|ом|е)?\b", re.I), lambda m: "Келп Форест" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bарф(а|у|ом|е)?\b", re.I), lambda m: "Арф" + (m.group(1).lower() if m.group(1) else "")),
    (re.compile(r"\bмр\.", re.I), lambda m: "Мр."),
    (re.compile(r"\bмс\.", re.I), lambda m: "Мс."),
    (re.compile(r"\bpsp\b", re.I), lambda m: "PSP"),
    (re.compile(r"\bstart\b", re.I), lambda m: "START"),
    (re.compile(r"\bselect\b", re.I), lambda m: "SELECT"),
    (re.compile(r"\bmemory stick\b", re.I), lambda m: "Memory Stick"),
]

TAG_RE = re.compile(r"\{[^}]*\}")


def decode_vitco_raw(raw: bytes) -> str:
    out: list[str] = []
    i = 0
    n = len(raw)
    while i < n:
        b = raw[i]
        if b == ord("{"):
            end = raw.find(b"}", i)
            if end >= 0:
                out.append(raw[i : end + 1].decode("latin1"))
                i = end + 1
                continue
            out.append(raw[i:].decode("latin1"))
            break
        if b in VITCO_BYTE_TO_CHAR:
            out.append(VITCO_BYTE_TO_CHAR[b])
        elif b < 128:
            out.append(chr(b))
        else:
            out.append("?")
        i += 1
    return "".join(out)


def restore_tag_casing(en_text: str, ru_text: str) -> str:
    """Restore original case of {...} tags from English reference."""
    en_tags = TAG_RE.findall(en_text)
    en_by_lower: dict[str, list[str]] = {}
    for t in en_tags:
        en_by_lower.setdefault(t.lower(), []).append(t)

    def repl(m: re.Match[str]) -> str:
        t = m.group(0)
        key = t.lower()
        bucket = en_by_lower.get(key)
        if bucket:
            return bucket.pop(0) if len(bucket) > 1 else bucket[0]
        return key

    return TAG_RE.sub(repl, ru_text)


def normalize_sentence_case(ru_text: str, en_text: str) -> str:
    """Convert ViT Co ALL-CAPS text into clean Sentence Case while preserving tags."""
    # If the English original is itself purely uppercase (e.g. short shout/banner), keep uppercase.
    en_plain = TAG_RE.sub("", en_text)
    en_alpha = [c for c in en_plain if c.isalpha()]
    keep_all_caps = bool(en_alpha) and all(c.isupper() for c in en_alpha) and len(en_alpha) <= 28

    parts = re.split(r"(\{[^}]*\})", ru_text)
    result: list[str] = []
    at_sentence_start = True

    for part in parts:
        if not part:
            continue
        if part.startswith("{") and part.endswith("}"):
            tl = part.lower()
            if tl in ("{n}", "{page_break}", "{p}") or tl.startswith("{i:") or tl.startswith("{insert:"):
                # Don't force uppercase mid-sentence after {i:keyword}, only after breaks/speaker names
                if tl in ("{n}", "{page_break}", "{p}") or "name_text" in tl:
                    at_sentence_start = True
            result.append(part)
            continue

        if keep_all_caps:
            result.append(part)
            continue

        chars = list(part.lower())
        dot_run = 0
        for idx, ch in enumerate(chars):
            if ch == ".":
                dot_run += 1
                # Single period ends a sentence; ellipsis ("..." / "..") continues the thought.
                at_sentence_start = (dot_run == 1)
                continue
            if dot_run > 1:
                at_sentence_start = False
            dot_run = 0
            if at_sentence_start and ch.isalpha():
                chars[idx] = ch.upper()
                at_sentence_start = False
            elif ch in "!?\n":
                at_sentence_start = True
            elif ch in ":":
                # Keep start flag only if speaker colon at end of text
                pass
            elif not ch.isspace() and ch not in "\"'(«-—":
                at_sentence_start = False

        seg = "".join(chars)
        for rx, fn in PROPER_REPLACEMENTS:
            seg = rx.sub(fn, seg)
        # Re-uppercase very first Cyrillic letter if proper noun pass kept it lowercase
        result.append(seg)

    out = "".join(result)
    # Clean up PS2 remnants & recurring ViT Co typos inside general strings
    out = re.sub(r"соньк[аиеуой]+ 2", "PSP", out, flags=re.I)
    out = re.sub(r"\bdualshock\s*2\b", "PSP", out, flags=re.I)
    out = re.sub(r"\(8\s*мб\)", "", out, flags=re.I)
    out = re.sub(r"\bкрасти[- ]крабс\b", "Красти Краб", out, flags=re.I)
    out = re.sub(r"\bбикини[- ]боттом\b", "Бикини Боттом", out, flags=re.I)
    out = re.sub(r"\b(имел|имеешь|имеет|имею)\s+ввиду\b", r"\1 в виду", out, flags=re.I)
    out = re.sub(r"\bНе плохо\b", "Неплохо", out)
    out = re.sub(r"\bне плохо\b", "неплохо", out)
    out = re.sub(r"\bхватить тратить\b", "хватит тратить", out, flags=re.I)
    out = re.sub(r"\bпонадобиться\b(?=\s+(?:найти|время|помощь|ещё|еще))", "понадобится", out, flags=re.I)
    out = re.sub(r"  +", " ", out)
    return out


def scene_fourcc(scene_name: str) -> int:
    """Convert 4-char scene stem (e.g. 'HB02', 'BOOT') to big-endian engine scnid."""
    if not scene_name:
        return 0
    raw = scene_name.upper().encode("ascii")
    if len(raw) != 4:
        raise ValueError(f"Scene tag must be 4 ASCII chars, got {scene_name!r}")
    return (raw[0] << 24) | (raw[1] << 16) | (raw[2] << 8) | raw[3]


def _critical_tags(text: str) -> list[str]:
    return [
        t.lower()
        for t in TAG_RE.findall(text)
        if any(k in t.lower() for k in ("sound:", "signal:", "teleport", "wait", "prompt"))
    ]


def extract_all_texts(en_iso: Path, ru_iso: Path) -> list[dict]:
    """Extract all Russian TEXT entries, emitting scene-scoped rows whenever an asset_id
    carries different strings/sounds across scenes (121+ colliding IDs in BFBB)."""
    en_idx = ps2_iso.read_iso_index(en_iso)
    ru_idx = ps2_iso.read_iso_index(ru_iso)

    # Collect every (scene, en_raw, ru_raw) per asset_id across all HIP files.
    per_aid: dict[str, list[tuple[str, str, bytes, bytes]]] = {}
    for rel in sorted(en_idx):
        if not rel.endswith(".HIP"):
            continue
        scn = Path(rel).stem.upper()
        if len(scn) != 4:
            continue
        eb = ps2_iso.read_iso_file(en_iso, en_idx, rel)
        rb = ps2_iso.read_iso_file(ru_iso, ru_idx, rel)
        ei = hip.inspect_data(eb)
        ri = hip.inspect_data(rb)
        ra_map = {a["id"]: a for a in ri["assets"]}
        for a in ei["assets"]:
            if a["type"] != "TEXT":
                continue
            aid = a["id"]
            ed = eb[a["offset"] : a["offset"] + a["size"]]
            ra = ra_map.get(aid)
            rd = rb[ra["offset"] : ra["offset"] + ra["size"]] if ra else ed
            eln = struct.unpack_from("<I", ed, 0)[0] if len(ed) >= 4 else 0
            rln = struct.unpack_from("<I", rd, 0)[0] if len(rd) >= 4 else 0
            en_raw = ed[4 : 4 + eln].rstrip(b"\x00")
            ru_raw = rd[4 : 4 + rln].rstrip(b"\x00")
            per_aid.setdefault(aid, []).append((scn, rel, en_raw, ru_raw))

    entries: list[dict] = []
    crit_errors: list[str] = []

    for aid in sorted(per_aid, key=lambda x: int(x, 16)):
        occs = per_aid[aid]
        resolved: list[tuple[str, str, str, str]] = []
        for scn, rel, en_raw, ru_raw in occs:
            en_str = en_raw.decode("latin1")
            scn_key = f"{scn}:{aid}"
            if scn_key in MANUAL_OVERRIDES:
                ru_clean = MANUAL_OVERRIDES[scn_key]
            elif aid in MANUAL_OVERRIDES:
                ru_clean = MANUAL_OVERRIDES[aid]
            elif ru_raw == en_raw:
                ru_clean = en_str
            else:
                decoded = decode_vitco_raw(ru_raw)
                decoded = restore_tag_casing(en_str, decoded)
                ru_clean = normalize_sentence_case(decoded, en_str)

            # Verify every single sound/signal/teleport/wait/prompt/var tag matches EN for THIS scene!
            en_ref_for_tags = EN_PSP_OVERRIDES.get(scn_key, EN_PSP_OVERRIDES.get(aid, en_str))
            if aid in ("37C3ED46",) and _critical_tags(en_ref_for_tags) == _critical_tags(ru_clean):
                pass
            elif _critical_tags(en_str) != _critical_tags(ru_clean):
                crit_errors.append(
                    f"{scn}:{aid} EN_tags={_critical_tags(en_str)} != RU_tags={_critical_tags(ru_clean)}"
                )
            resolved.append((scn, rel, en_str, ru_clean))

        distinct_ru = {r[3] for r in resolved}
        distinct_en = {r[2] for r in resolved}
        translated_ru = {r[3] for r in resolved if r[3] != r[2]}
        if len(distinct_en) == 1 and len(translated_ru) == 1:
            # Identical EN source and a single unambiguous RU translation (even if some shared
            # archives like MNU5/PG12/GY04 were left untranslated by ViT Co) -> emit global entry!
            scn0, rel0, en0, _ru0 = next(r for r in resolved if r[3] != r[2])
            ru0 = next(iter(translated_ru))
            entries.append({"id": aid, "scene": "", "file": rel0, "en": en0, "ru": ru0})
        elif len(distinct_ru) == 1 and len(distinct_en) == 1:
            # Unchanged across every scene -> skip
            continue
        else:
            # Scene-dependent asset_id: emit exact per-scene entry so dialogues/sounds NEVER cross-contaminate!
            seen_scns: set[str] = set()
            for scn, rel, en_str, ru_clean in resolved:
                if scn in seen_scns:
                    continue
                seen_scns.add(scn)
                if ru_clean != en_str:
                    entries.append({"id": aid, "scene": scn, "file": rel, "en": en_str, "ru": ru_clean})

    if crit_errors:
        raise ValueError(f"Critical sound/signal tag mismatches ({len(crit_errors)}):\n" + "\n".join(crit_errors[:10]))
    return entries


# ---------------------------------------------------------------------------
# Font atlas generation (font1_sb 256x256 T4 + font_sb 256x512 T4)
# ---------------------------------------------------------------------------

def _decode_t4_to_alpha(tex: dict) -> bytearray:
    w, h = tex["width"], tex["height"]
    clut = tex["clut"]
    lin = tex["linear"]
    alpha = bytearray(w * h)
    for i, b in enumerate(lin):
        alpha[2 * i] = clut[(b & 0xF) * 4 + 3]
        alpha[2 * i + 1] = clut[((b >> 4) & 0xF) * 4 + 3]
    return alpha


def _quantize_alpha_to_clut(alpha: bytearray, clut: bytes) -> bytearray:
    """Map 0..255 alpha values to nearest index in the 16-entry RGBA8888 CLUT."""
    clut_a = [clut[i * 4 + 3] for i in range(16)]
    lut = bytearray(256)
    for a in range(256):
        best_i = 0
        best_d = 999
        for ci, ca in enumerate(clut_a):
            d = abs(a - ca)
            if d < best_d:
                best_d = d
                best_i = ci
        lut[a] = best_i

    out = bytearray(len(alpha) // 2)
    for i in range(len(out)):
        lo = lut[alpha[2 * i]]
        hi = lut[alpha[2 * i + 1]]
        out[i] = lo | (hi << 4)
    return out


def _render_gdi_glyphs(
    chars: list[str],
    cell_w: int = 18,
    cell_h: int = 22,
    font_name: str = "Arial",
    font_height: int = -19,
    weight: int = 600,
    y_offset: int = 0,
) -> dict[str, bytearray]:
    """Render antialiased grayscale alpha bitmaps (cell_w x cell_h) using Windows GDI32."""
    gdi32 = ctypes.windll.gdi32
    user32 = ctypes.windll.user32

    class BITMAPINFOHEADER(ctypes.Structure):
        _fields_ = [
            ("biSize", wt.DWORD),
            ("biWidth", wt.LONG),
            ("biHeight", wt.LONG),
            ("biPlanes", wt.WORD),
            ("biBitCount", wt.WORD),
            ("biCompression", wt.DWORD),
            ("biSizeImage", wt.DWORD),
            ("biXPelsPerMeter", wt.LONG),
            ("biYPelsPerMeter", wt.LONG),
            ("biClrUsed", wt.DWORD),
            ("biClrImportant", wt.DWORD),
        ]

    class BITMAPINFO(ctypes.Structure):
        _fields_ = [("bmiHeader", BITMAPINFOHEADER), ("bmiColors", wt.DWORD * 3)]

    # Render at 2x supersampling for crisp 4-bit antialiasing, then box-downsample 2x2
    ss = 2
    bw, bh = cell_w * ss, cell_h * ss

    hdc_screen = user32.GetDC(0)
    hdc = gdi32.CreateCompatibleDC(hdc_screen)

    bmi = BITMAPINFO()
    bmi.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.bmiHeader.biWidth = bw
    bmi.bmiHeader.biHeight = -bh  # top-down DIB
    bmi.bmiHeader.biPlanes = 1
    bmi.bmiHeader.biBitCount = 32
    bmi.bmiHeader.biCompression = 0  # BI_RGB

    bits_ptr = ctypes.c_void_p()
    hbmp = gdi32.CreateDIBSection(hdc, ctypes.byref(bmi), 0, ctypes.byref(bits_ptr), None, 0)
    old_bmp = gdi32.SelectObject(hdc, hbmp)

    # ANTIALIASED_QUALITY = 4
    hfont = gdi32.CreateFontW(
        font_height * ss, 0, 0, 0, weight, 0, 0, 0,
        204,  # RUSSIAN_CHARSET
        0, 0, 4, 0, font_name,
    )
    old_font = gdi32.SelectObject(hdc, hfont)
    gdi32.SetBkMode(hdc, 1)  # TRANSPARENT
    gdi32.SetTextColor(hdc, 0x00FFFFFF)

    buf_size = bw * bh * 4
    glyphs: dict[str, bytearray] = {}
    rect = wt.RECT(0, y_offset * ss, bw, bh)

    for ch in chars:
        ctypes.memset(bits_ptr, 0, buf_size)
        # DT_CENTER(1) | DT_TOP(0) | DT_NOPREFIX(0x800) | DT_SINGLELINE(0x20)
        user32.DrawTextW(hdc, ch, len(ch), ctypes.byref(rect), 0x821)
        raw = ctypes.string_at(bits_ptr, buf_size)
        out = bytearray(cell_w * cell_h)
        for y in range(cell_h):
            for x in range(cell_w):
                acc = 0
                for sy in range(ss):
                    row_off = (y * ss + sy) * bw
                    for sx in range(ss):
                        px = row_off + (x * ss + sx)
                        acc += raw[px * 4]  # B channel of white text on black
                out[y * cell_w + x] = acc // (ss * ss)
        glyphs[ch] = out

    gdi32.SelectObject(hdc, old_font)
    gdi32.DeleteObject(hfont)
    gdi32.SelectObject(hdc, old_bmp)
    gdi32.DeleteObject(hbmp)
    gdi32.DeleteDC(hdc)
    user32.ReleaseDC(0, hdc_screen)
    return glyphs


def _blit_cell(dst: bytearray, dst_w: int, slot: int, cell: bytearray, cell_w: int = 18, cell_h: int = 22, cols: int = 14) -> None:
    cx = (slot % cols) * cell_w
    cy = (slot // cols) * cell_h
    for dy in range(cell_h):
        d_off = (cy + dy) * dst_w + cx
        s_off = dy * cell_w
        dst[d_off : d_off + cell_w] = cell[s_off : s_off + cell_w]


def _extract_cell(src: bytearray, src_w: int, slot: int, cell_w: int = 18, cell_h: int = 22, cols: int = 14) -> bytearray:
    cx = (slot % cols) * cell_w
    cy = (slot // cols) * cell_h
    out = bytearray(cell_w * cell_h)
    for dy in range(cell_h):
        s_off = (cy + dy) * src_w + cx
        out[dy * cell_w : (dy + 1) * cell_w] = src[s_off : s_off + cell_w]
    return out


def build_font_atlases(en_iso: Path, ru_iso: Path, preview_dir: Path | None = None) -> list[dict]:
    en_idx = ps2_iso.read_iso_index(en_iso)
    ru_idx = ps2_iso.read_iso_index(ru_iso)

    eb = ps2_iso.read_iso_file(en_iso, en_idx, "FONT.HIP")
    rb = ps2_iso.read_iso_file(ru_iso, ru_idx, "FONT.HIP")
    ei = hip.inspect_data(eb)
    ri = hip.inspect_data(rb)

    def get_tex(buf: bytes, inf: dict, aid_hex: str) -> dict:
        a = [x for x in inf["assets"] if x["id"] == aid_hex][0]
        return ps2_texture.decode_ps2_rwtx(buf[a["offset"] : a["offset"] + a["size"]], a["debug_name"])

    en_font_sb = get_tex(eb, ei, f"{FONT_SB_TEX_ID:08X}")
    en_font1_sb = get_tex(eb, ei, f"{FONT1_SB_TEX_ID:08X}")
    ru_font1_sb = get_tex(rb, ri, f"{FONT1_SB_TEX_ID:08X}")

    # --- 1. font1_sb (256x256 T4): keep slots 0..70 + bottom-right 6x8 sysfont, add slots 71..107 ---
    f1_alpha = _decode_t4_to_alpha(en_font1_sb)
    ru1_alpha = _decode_t4_to_alpha(ru_font1_sb)
    # Render extra punctuation (« » № —) for font1_sb via bold Comic Sans / Arial Bold
    f1_punct = _render_gdi_glyphs(["«", "»", "№", "—"], font_name="Arial", font_height=-15, weight=800, y_offset=2)

    for idx, cp in enumerate(FONT1_EXTRA_CP1251):
        slot = 71 + idx
        if cp in VITCO_FONT1_SLOTS:
            cell = _extract_cell(ru1_alpha, 256, VITCO_FONT1_SLOTS[cp])
            _blit_cell(f1_alpha, 256, slot, cell)
        elif cp == 0xA8:  # Ё = Е (slot 8) + diaeresis dots from Ä (slot 60 in original EN font1_sb)
            e_cell = _extract_cell(f1_alpha, 256, 8)
            a_uml = _extract_cell(f1_alpha, 256, 60)  # Ä has two dots at top rows 0..4
            # Shift E down by 1 px so dots fit cleanly above without clipping
            yo = bytearray(18 * 22)
            for y in range(4, 21):
                for x in range(18):
                    yo[(y + 1) * 18 + x] = e_cell[y * 18 + x]
            # Copy top 4 rows of Ä dots (centered)
            for y in range(0, 5):
                for x in range(18):
                    yo[y * 18 + x] = max(yo[y * 18 + x], a_uml[y * 18 + x])
            _blit_cell(f1_alpha, 256, slot, yo)
        else:
            ch = bytes([cp]).decode("cp1251")
            _blit_cell(f1_alpha, 256, slot, f1_punct[ch])

    f1_lin = _quantize_alpha_to_clut(f1_alpha, en_font1_sb["clut"])
    f1_swz, f1_is_swz = ps2_texture.psp_swizzle_bytes(bytes(f1_lin), 256 // 2, 256)

    # --- 2. font_sb (256x512 T4): keep top 256x256 (slots 0..124), render slots 125..194 ---
    fsb_top = _decode_t4_to_alpha(en_font_sb)
    fsb_alpha = bytearray(256 * 512)
    fsb_alpha[: 256 * 256] = fsb_top
    # Clear the unused bottom-right 6x8 copy in font_sb (rows 232..255) so slots 140+ are spotless
    for y in range(198, 256):
        fsb_alpha[y * 256 : (y + 1) * 256] = bytes(256)

    # Render Arial Cyrillic matching original font_sb metrics (caps y=4..17, height=14, baseline y=17).
    # Wide glyphs (Ж, Ф, Ш, Щ, Ю, №) are rendered at FULL height (font_height=-19) on a wider scratch
    # canvas and horizontally resampled to fit inside 18px with side padding, keeping cap height uniform.
    # Em-dash (—) is drawn cleanly at 14x2px centered horizontally so it never clips cell edges.
    fsb_chars = [bytes([cp]).decode("cp1251") for cp in FONT_SB_EXTRA_CP1251]
    wide_chars = set("ЖЩЮ№")
    fsb_glyphs = _render_gdi_glyphs(
        fsb_chars,
        font_name="Arial",
        font_height=-19,
        weight=500,
        y_offset=1,
    )
    # Fine-align vertical baseline using rendered 'А' vs original 'A' (bottom y=17)
    ref_a = fsb_glyphs["А"]
    ys = [y for y in range(22) for x in range(18) if ref_a[y * 18 + x] > 32]
    dy_fix = 17 - max(ys) if ys else 0
    if dy_fix != 0:
        fsb_glyphs = _render_gdi_glyphs(
            fsb_chars,
            font_name="Arial",
            font_height=-19,
            weight=500,
            y_offset=1 + dy_fix,
        )
    # Render wide full-height glyphs at cell_w=24 and compress horizontally to 16px inside 18px cell.
    wide_raw = _render_gdi_glyphs(
        [c for c in fsb_chars if c in wide_chars],
        cell_w=24,
        cell_h=22,
        font_name="Arial",
        font_height=-19,
        weight=500,
        y_offset=1 + dy_fix,
    )
    for ch, src in wide_raw.items():
        # Find tight horizontal extent of rendered glyph in 24px canvas
        xs = [x for y in range(22) for x in range(24) if src[y * 24 + x] > 16]
        if not xs:
            continue
        x0, x1 = min(xs), max(xs)
        src_w = max(1, x1 - x0 + 1)
        dst_w = min(16, src_w)  # keep >=1px margin on left and right
        dst_x0 = (18 - dst_w) // 2
        cell = bytearray(18 * 22)
        for y in range(22):
            for dx in range(dst_w):
                # Area-average horizontal resample
                fx0 = x0 + (dx * src_w) / dst_w
                fx1 = x0 + ((dx + 1) * src_w) / dst_w
                ix0 = int(fx0)
                ix1 = min(23, int(fx1))
                acc = 0.0
                wsum = 0.0
                for ix in range(ix0, ix1 + 1):
                    lo = max(fx0, float(ix))
                    hi = min(fx1, float(ix + 1))
                    wt_px = max(0.0, hi - lo)
                    acc += src[y * 24 + ix] * wt_px
                    wsum += wt_px
                cell[y * 18 + dst_x0 + dx] = int(round(acc / wsum)) if wsum > 0 else 0
        fsb_glyphs[ch] = cell

    # Crisp centered em-dash (—): 14x2px inside 18x22 cell (x=2..15, y=12..13).
    dash_cell = bytearray(18 * 22)
    for y in (12, 13):
        for x in range(2, 16):
            dash_cell[y * 18 + x] = 255
    fsb_glyphs["—"] = dash_cell

    # Original font_sb char_set has exactly 117 entries (slots 0..116, ending at '|' on row 8 col 4).
    for idx, ch in enumerate(fsb_chars):
        slot = 117 + idx
        _blit_cell(fsb_alpha, 256, slot, fsb_glyphs[ch])

    fsb_lin = _quantize_alpha_to_clut(fsb_alpha, en_font_sb["clut"])
    fsb_swz, fsb_is_swz = ps2_texture.psp_swizzle_bytes(bytes(fsb_lin), 256 // 2, 512)

    if preview_dir is not None:
        preview_dir.mkdir(parents=True, exist_ok=True)
        _write_alpha_preview_png(preview_dir / "font1_sb_psp_ru.png", 256, 256, f1_alpha)
        _write_alpha_preview_png(preview_dir / "font_sb_psp_ru.png", 256, 512, fsb_alpha)

    return [
        {
            "name": "font_sb",
            "tex_id": FONT_SB_TEX_ID,
            "width": 256,
            "height": 512,
            "depth": 4,
            "flags": 1 if fsb_is_swz else 0,
            "clut": bytes(en_font_sb["clut"]),
            "pixels": fsb_swz,
        },
        {
            "name": "font1_sb",
            "tex_id": FONT1_SB_TEX_ID,
            "width": 256,
            "height": 256,
            "depth": 4,
            "flags": 1 if f1_is_swz else 0,
            "clut": bytes(en_font1_sb["clut"]),
            "pixels": f1_swz,
        },
    ]


def _write_alpha_preview_png(path: Path, w: int, h: int, alpha: bytearray) -> None:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw = bytearray()
    bg = (40, 20, 60)
    for y in range(h):
        raw.append(0)
        row_off = y * w
        for x in range(w):
            a = alpha[row_off + x]
            r = (255 * a + bg[0] * (255 - a)) // 255
            g = (255 * a + bg[1] * (255 - a)) // 255
            b = (255 * a + bg[2] * (255 - a)) // 255
            raw.extend((r, g, b, 255))
    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(bytes(raw), 6))
        + chunk(b"IEND", b"")
    )
    path.write_bytes(png)


def pack_rloc(entries: list[dict], fonts: list[dict], en_overrides: dict[str, str] | None = None) -> bytes:
    """Pack RU text table + EN PSP override table + CP1251 xTextAsset blob + font textures into ru_loc.bin (RLOC v3).

    Each PspLocTextEntry is 16 bytes: (asset_id, scene_id, blob_offset, asset_size),
    sorted by (asset_id, scene_id). scene_id == 0 is a global fallback across scenes.
    """
    allowed_bytes = set(range(0x20, 0x7F)) | {0x09, 0x0A, 0x0D, 0xAE, 0xA9, 0x99} | set(FONT_SB_EXTRA_CP1251)
    bad_chars: list[tuple[str, str]] = []

    def encode_table(triples: list[tuple[str, str, str]]) -> list[tuple[int, int, bytes]]:
        rows: list[tuple[int, int, bytes]] = []
        seen_keys: set[tuple[int, int]] = set()
        for id_hex, scn_name, raw_txt in sorted(triples, key=lambda item: (int(item[0], 16), scene_fourcc(item[1]))):
            aid = int(id_hex, 16)
            scnid = scene_fourcc(scn_name)
            if (aid, scnid) in seen_keys:
                raise ValueError(f"Duplicate key ({id_hex}, {scn_name!r})")
            seen_keys.add((aid, scnid))
            txt = raw_txt.replace("…", "...").replace("–", "—").replace("“", '"').replace("”", '"').replace("’", "'")
            if txt.count("{") != txt.count("}"):
                raise ValueError(f"Unbalanced braces in {scn_name}:{id_hex}: {txt!r}")
            try:
                cp = txt.encode("cp1251")
            except UnicodeEncodeError as exc:
                bad_chars.append((f"{scn_name}:{id_hex}", str(exc)))
                continue
            for b in cp:
                if b not in allowed_bytes:
                    bad_chars.append((f"{scn_name}:{id_hex}", f"unsupported byte 0x{b:02X} in {txt!r}"))
                    break
            rows.append((aid, scnid, cp))
        return rows

    ru_rows = encode_table([(e["id"], e.get("scene", ""), e["ru"]) for e in entries])
    en_triples: list[tuple[str, str, str]] = []
    for key, txt in (en_overrides or {}).items():
        if ":" in key:
            scn, id_hex = key.split(":", 1)
        else:
            scn, id_hex = "", key
        en_triples.append((id_hex, scn, txt))
    en_rows = encode_table(en_triples)

    if bad_chars:
        raise ValueError(f"Encoding errors ({len(bad_chars)}): {bad_chars[:5]}")

    # Build shared text blob (each xTextAsset = u32 len + cp1251 bytes + '\0', 4-byte aligned)
    ru_entries_bin = bytearray()
    en_entries_bin = bytearray()
    text_blob = bytearray()

    def append_rows(rows: list[tuple[int, int, bytes]], table_bin: bytearray) -> None:
        for aid, scnid, cp in rows:
            while len(text_blob) & 3:
                text_blob.append(0)
            off = len(text_blob)
            asset_size = 4 + len(cp) + 1
            text_blob.extend(struct.pack("<I", len(cp)))
            text_blob.extend(cp)
            text_blob.append(0)
            table_bin.extend(struct.pack("<IIII", aid, scnid, off, asset_size))

    append_rows(ru_rows, ru_entries_bin)
    append_rows(en_rows, en_entries_bin)
    while len(text_blob) & 15:
        text_blob.append(0)

    header_size = 44
    ru_table_off = header_size
    en_table_off = ru_table_off + len(ru_entries_bin)
    text_blob_off = en_table_off + len(en_entries_bin)
    font_table_off = (text_blob_off + len(text_blob) + 15) & ~15
    font_table_size = len(fonts) * 24
    font_data_cursor = (font_table_off + font_table_size + 15) & ~15

    font_entries = bytearray()
    font_blob = bytearray()
    for f in fonts:
        clut = f["clut"]
        pixels = f["pixels"]
        clut_off = font_data_cursor + len(font_blob)
        font_blob.extend(clut)
        while len(font_blob) & 15:
            font_blob.append(0)
        pixels_off = font_data_cursor + len(font_blob)
        font_blob.extend(pixels)
        while len(font_blob) & 15:
            font_blob.append(0)
        font_entries.extend(
            struct.pack(
                "<IHHHHIII",
                f["tex_id"],
                f["width"],
                f["height"],
                f["depth"],
                f["flags"],
                clut_off,
                pixels_off,
                len(pixels),
            )
        )

    body = bytearray()
    body.extend(ru_entries_bin)
    body.extend(en_entries_bin)
    body.extend(text_blob)
    while header_size + len(body) < font_table_off:
        body.append(0)
    body.extend(font_entries)
    while header_size + len(body) < font_data_cursor:
        body.append(0)
    body.extend(font_blob)

    crc = zlib.crc32(body) & 0xFFFFFFFF
    header = struct.pack(
        "<4sIIIIIIIIII",
        RLOC_MAGIC,
        RLOC_VERSION,
        len(ru_rows),
        ru_table_off,
        len(en_rows),
        en_table_off,
        text_blob_off,
        len(text_blob),
        len(fonts),
        font_table_off,
        crc,
    )
    assert len(header) == header_size
    return header + bytes(body)


def main() -> int:
    ap = argparse.ArgumentParser(description="Build PSP ru_loc.bin Russian localization pack.")
    ap.add_argument(
        "--en-iso",
        type=Path,
        default=ROOT / "iso" / "Nickelodeon SpongeBob SquarePants - Battle for Bikini Bottom (USA)" / "Nickelodeon SpongeBob SquarePants - Battle for Bikini Bottom (USA).iso",
    )
    ap.add_argument(
        "--ru-iso",
        type=Path,
        default=None,
        help="Path to the ViT Co Russian PS2 SLUS-20680 ISO (required for font/text extraction)",
    )
    ap.add_argument("--strings-json", type=Path, help="Optional pre-edited JSON dictionary to pack instead of extracting")
    ap.add_argument("--out-dir", type=Path, default=ROOT / "data" / "private" / "ru_loc")
    ap.add_argument("--preview-dir", type=Path, default=None)
    args = ap.parse_args()

    if args.ru_iso is None or not args.ru_iso.is_file():
        ap.error("--ru-iso must point to an existing ViT Co Russian PS2 SLUS-20680 ISO")

    args.out_dir.mkdir(parents=True, exist_ok=True)
    json_path = args.out_dir / "ru_strings.json"

    if args.strings_json and args.strings_json.exists():
        entries = json.loads(args.strings_json.read_text(encoding="utf-8"))
        print(f"Loaded {len(entries)} entries from {args.strings_json}")
    else:
        entries = extract_all_texts(args.en_iso, args.ru_iso)
        json_path.write_text(json.dumps(entries, ensure_ascii=False, indent=2), encoding="utf-8")
        print(f"Extracted {len(entries)} translated TEXT entries -> {json_path}")

    fonts = build_font_atlases(args.en_iso, args.ru_iso, preview_dir=args.preview_dir)
    blob = pack_rloc(entries, fonts, en_overrides=EN_PSP_OVERRIDES)
    out_bin = args.out_dir / "ru_loc.bin"
    out_bin.write_bytes(blob)
    print(f"Wrote {out_bin} ({len(blob):,} bytes, ru_texts={len(entries)}, en_psp={len(EN_PSP_OVERRIDES)}, fonts={len(fonts)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
