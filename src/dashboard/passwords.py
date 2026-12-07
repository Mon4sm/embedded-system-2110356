import argparse
import getpass
import secrets
import string

import psycopg
from argon2.low_level import Type, hash_secret_raw


def password_hash(password: str, salt: str) -> str:
    """Use the main site's Argon2id parameters and hexadecimal output."""
    return hash_secret_raw(
        password.encode(),
        salt.encode("ascii"),
        time_cost=2,
        memory_cost=19456,
        parallelism=1,
        hash_len=32,
        type=Type.ID,
    ).hex()


def main():
    parser = argparse.ArgumentParser(description="Create or update an embedded dashboard account.")
    parser.add_argument("username")
    args = parser.parse_args()
    username = args.username
    if not 1 <= len(username) <= 50 or any(not 33 <= ord(char) <= 126 or char == ":" for char in username):
        parser.error("username must be 1–50 printable ASCII characters without spaces or colons")

    password = getpass.getpass("Password: ")
    if not 1 <= len(password) <= 256 or not password.isascii() or not password.isprintable():
        parser.error("password must be 1–256 printable ASCII characters")
    if password != getpass.getpass("Confirm password: "):
        parser.error("passwords do not match")

    alphabet = string.ascii_letters + string.digits
    salt = "".join(secrets.choice(alphabet) for _ in range(16))
    with psycopg.connect() as db:
        db.execute(
            """
            INSERT INTO users (username, password, salt) VALUES (%s, %s, %s)
            ON CONFLICT (username) DO UPDATE SET password = EXCLUDED.password, salt = EXCLUDED.salt
            """,
            (username, password_hash(password, salt), salt),
        )
    print(f"Saved dashboard account for {username}.")


if __name__ == "__main__":
    main()
