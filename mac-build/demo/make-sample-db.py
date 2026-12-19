#!/usr/bin/env python3
"""Builds a small sample Messages database for screenshots and demos.

    python3 make-sample-db.py /tmp/sample-chat.db
    open -n /Applications/Telegram.app --env TDESKTOP_IMESSAGE_DB=/tmp/sample-chat.db

Every name is made up, and the numbers are from the 555-01xx range kept
for fiction in North America.
"""
import sqlite3
import sys
import time
import uuid

APPLE_EPOCH = 978307200


def apple_ns(minutes_ago):
    return int((time.time() - minutes_ago * 60 - APPLE_EPOCH) * 1e9)


CHATS = [
    # (title, number or None for a group, [(minutes ago, from me, text)], unread)
    ("Emma Clarke", "+12025550101", [
        (190, False, "Hey! Are you free on Saturday?"),
        (186, True, "Yep, nothing planned. What are you thinking?"),
        (180, False, "Coffee by the lake and then a walk around the island ☀️"),
        (171, True, "Sounds perfect. What time?"),
        (165, False, "Eleven? I'll bring cinnamon buns"),
        (160, True, "Eleven works, I'll sort out the coffee"),
        (14, False, "Don't forget a blanket, it gets windy by the pier"),
        (12, False, "And tell Jake he's welcome too!"),
    ], 2),
    ("Jake Miller", "+12025550112", [
        (300, False, "Thanks for last night!"),
        (296, True, "Likewise, it was a lot of fun"),
        (35, True, "Emma wants to know if you're up for coffee on Saturday"),
    ], 0),
    ("Family", None, [
        (90, False, "Dinner at Grandma's on Sunday at 5"),
        (61, True, "We'll be there! I'll bring dessert 🍰"),
    ], 0),
    ("Mia Chen", "+12025550127", [
        (720, True, "Do you still have the book I lent you?"),
        (650, False, "Yes! I'll drop it off on Monday"),
        (48, False, "Have you seen the new exhibition at the museum?"),
    ], 1),
    ("Oliver Hayes", "+12025550134", [
        (1500, False, "Happy birthday! 🎉"),
        (1440, True, "Thank you so much!"),
    ], 0),
    ("Sarah Novak", "+12025550148", [
        (2900, True, "Sending the photos tonight"),
        (2880, False, "Great, thanks!"),
    ], 0),
    ("Book Club", None, [
        (4400, False, "We're moving to Thursday this week"),
        (4380, True, "OK, count me in"),
    ], 0),
]

SCHEMA = """
CREATE TABLE handle (ROWID INTEGER PRIMARY KEY, id TEXT, service TEXT);
CREATE TABLE chat (ROWID INTEGER PRIMARY KEY, guid TEXT UNIQUE, style INTEGER,
    chat_identifier TEXT, service_name TEXT, display_name TEXT,
    properties BLOB, last_read_message_timestamp INTEGER DEFAULT 0,
    is_filtered INTEGER DEFAULT 0, is_archived INTEGER DEFAULT 0);
CREATE TABLE chat_handle_join (chat_id INTEGER, handle_id INTEGER);
CREATE TABLE message (ROWID INTEGER PRIMARY KEY, guid TEXT UNIQUE, text TEXT,
    attributedBody BLOB, handle_id INTEGER DEFAULT 0, service TEXT,
    date INTEGER, date_read INTEGER DEFAULT 0,
    date_delivered INTEGER DEFAULT 0, date_retracted INTEGER DEFAULT 0,
    is_from_me INTEGER DEFAULT 0, is_read INTEGER DEFAULT 0,
    is_delivered INTEGER DEFAULT 1, is_sent INTEGER DEFAULT 0,
    is_finished INTEGER DEFAULT 1, error INTEGER DEFAULT 0,
    item_type INTEGER DEFAULT 0, is_system_message INTEGER DEFAULT 0,
    is_service_message INTEGER DEFAULT 0, is_spam INTEGER DEFAULT 0,
    associated_message_guid TEXT, associated_message_type INTEGER DEFAULT 0,
    associated_message_emoji TEXT, thread_originator_guid TEXT,
    payload_data BLOB);
CREATE TABLE chat_message_join (chat_id INTEGER, message_id INTEGER,
    message_date INTEGER);
CREATE TABLE attachment (ROWID INTEGER PRIMARY KEY, guid TEXT, filename TEXT,
    mime_type TEXT, transfer_name TEXT, total_bytes INTEGER,
    hide_attachment INTEGER DEFAULT 0);
CREATE TABLE message_attachment_join (message_id INTEGER,
    attachment_id INTEGER);
"""


def main(path):
    db = sqlite3.connect(path)
    db.executescript(
        "".join(f"DROP TABLE IF EXISTS {t};" for t in (
            "handle", "chat", "chat_handle_join", "message",
            "chat_message_join", "attachment", "message_attachment_join"))
        + SCHEMA)
    group_members = ["+12025550101", "+12025550112", "+12025550127"]
    handles = {}

    def handle(number):
        if number not in handles:
            handles[number] = db.execute(
                "INSERT INTO handle (id, service) VALUES (?, 'iMessage')",
                (number,)).lastrowid
        return handles[number]

    for index, (title, number, messages, unread) in enumerate(CHATS):
        group = number is None
        identifier = f"chat{100000 + index}" if group else number
        guid = f"iMessage;{'+' if group else '-'};{identifier}"
        chat = db.execute(
            "INSERT INTO chat (guid, style, chat_identifier, service_name,"
            " display_name) VALUES (?, ?, ?, 'iMessage', ?)",
            (guid, 43 if group else 45, identifier, title)).lastrowid
        members = group_members if group else [number]
        for member in members:
            db.execute("INSERT INTO chat_handle_join VALUES (?, ?)",
                       (chat, handle(member)))
        incoming = [m for m in messages if not m[1]]
        unread_from = len(incoming) - unread
        seen = 0
        for minutes, from_me, text in messages:
            date = apple_ns(minutes)
            sender = 0 if from_me else handle(
                members[seen % len(members)] if group else number)
            is_read = 1
            if not from_me:
                is_read = 0 if seen >= unread_from else 1
                seen += 1
            message = db.execute(
                "INSERT INTO message (guid, text, handle_id, service, date,"
                " date_read, date_delivered, is_from_me, is_read, is_sent)"
                " VALUES (?, ?, ?, 'iMessage', ?, ?, ?, ?, ?, ?)",
                (str(uuid.uuid4()).upper(), text, sender, date,
                 date if from_me else 0, date, int(from_me), is_read,
                 int(from_me))).lastrowid
            db.execute("INSERT INTO chat_message_join VALUES (?, ?, ?)",
                       (chat, message, date))
    db.commit()
    db.close()


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "sample-chat.db")
