#!/usr/bin/env python3
"""spotify_login.py - one-time Spotify login on the Mac for the ESP32 (docs/architecture.md).

The ESP32 asks Spotify "what is playing?" with a refresh token of your own Spotify app.
Spotify does not let the ESP32 log in itself (no HTTPS redirect there), so this script does the
login once in the browser and prints the token. Nothing is written to disk: copy the printed
lines into the Arduino Serial Monitor.

Before:  developer.spotify.com > Dashboard > Create app
         - Redirect URI:  http://127.0.0.1:8888/callback   (exactly this)
         - API: "Web API"
         Then Settings: copy Client ID and Client secret.
Run:     python3 spotify_login.py
"""
import base64
import getpass
import http.server
import json
import secrets
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request
import webbrowser

REDIRECT = "http://127.0.0.1:8888/callback"
SCOPES = "user-read-currently-playing user-read-playback-state"


def post_token(client_id, client_secret, form):
    basic = base64.b64encode(f"{client_id}:{client_secret}".encode()).decode()
    request = urllib.request.Request(
        "https://accounts.spotify.com/api/token",
        data=urllib.parse.urlencode(form).encode(),
        headers={"Authorization": "Basic " + basic, "Content-Type": "application/x-www-form-urlencoded"})
    with urllib.request.urlopen(request, timeout=15) as answer:
        return json.load(answer)


def now_playing(token):
    request = urllib.request.Request("https://api.spotify.com/v1/me/player/currently-playing",
                                     headers={"Authorization": "Bearer " + token})
    with urllib.request.urlopen(request, timeout=15) as answer:
        if answer.status == 204:
            return None
        return json.load(answer)


def main():
    print(__doc__.split("Before:")[0].strip(), "\n")
    client_id = input("Client ID: ").strip()
    client_secret = getpass.getpass("Client secret (wird nicht angezeigt): ").strip()
    if not client_id or not client_secret:
        sys.exit("Client ID und Client secret werden gebraucht.")

    state = secrets.token_urlsafe(16)
    result = {}

    class Callback(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            query = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
            ok = query.get("state", [""])[0] == state and "code" in query
            result["code"] = query["code"][0] if ok else None
            result["error"] = query.get("error", [""])[0]
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.end_headers()
            text = "Fertig - zurück zum Terminal." if ok else "Anmeldung abgebrochen."
            self.wfile.write(f"<h2>{text}</h2>".encode())
            threading.Thread(target=server.shutdown).start()

        def log_message(self, *args):
            pass

    server = http.server.HTTPServer(("127.0.0.1", 8888), Callback)
    url = "https://accounts.spotify.com/authorize?" + urllib.parse.urlencode({
        "client_id": client_id, "response_type": "code", "redirect_uri": REDIRECT,
        "scope": SCOPES, "state": state})
    print("\nDer Browser öffnet sich. Mit deinem Spotify-Konto anmelden und 'Zustimmen' tippen.")
    print("Falls er nicht aufgeht, diese Adresse öffnen:\n" + url + "\n")
    webbrowser.open(url)
    server.serve_forever()

    if not result.get("code"):
        sys.exit("Keine Anmeldung erhalten (" + (result.get("error") or "abgebrochen") + ").")
    tokens = post_token(client_id, client_secret, {
        "grant_type": "authorization_code", "code": result["code"], "redirect_uri": REDIRECT})
    refresh = tokens.get("refresh_token")
    if not refresh:
        sys.exit("Spotify hat kein Refresh-Token geliefert.")

    try:   # proves that app, account (Premium) and scopes work
        playing = now_playing(tokens["access_token"])
        if playing and playing.get("item"):
            item = playing["item"]
            print("Test ok: Spotify spielt gerade", item["artists"][0]["name"], "-", item["name"])
        else:
            print("Test ok: Anmeldung geht (gerade spielt nichts).")
    except urllib.error.HTTPError as e:
        print(f"Achtung: Abfrage 'gerade läuft' ging nicht (HTTP {e.code}). Premium aktiv? App im Dashboard ok?")

    print("\nDiese drei Zeilen nacheinander in den seriellen Monitor des ESP32 eingeben (je + Enter):\n")
    print("spotify_id=" + client_id)
    print("spotify_secret=" + client_secret)
    print("spotify_refresh=" + refresh)
    print("\nDie Werte nirgends sonst speichern oder weitergeben. Danach das Terminal-Fenster schließen.")


if __name__ == "__main__":
    main()
