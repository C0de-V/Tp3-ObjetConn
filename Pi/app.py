import asyncio
import json
import os
import threading
from datetime import datetime

from bleak import BleakClient, BleakScanner
from bleak.exc import BleakError
from flask import Flask, redirect, render_template, request, url_for

app = Flask(__name__)

FICHIER_BD = "data.json"
DEVICE_NAME = "Coffre_ValMarco"
SERVICE_UUID = "df0a1236-f7ce-4f49-8ca1-3677b84b58c1"
AUTH_REQ_UUID = "563a715c-d3c5-4817-9e6d-ee6aec89e223"
AUTH_RES_UUID = "563a715c-d3c5-4817-9e6d-ee6aec89e224"

verrou_bd = threading.Lock()


def charger_bd():
    if not os.path.exists(FICHIER_BD):
        return {"utilisateurs": {}, "journaux": []}
    with open(FICHIER_BD, "r", encoding="utf-8") as f:
        return json.load(f)


def sauvegarder_bd(bd):
    with open(FICHIER_BD, "w", encoding="utf-8") as f:
        json.dump(bd, f, indent=2, ensure_ascii=False)


def code_valide(texte):
    return texte.isdigit() and 4 <= len(texte) <= 6


def verifier_et_journaliser(texte):
    with verrou_bd:
        bd = charger_bd()

        if ":" in texte:
            user, mdp = texte.split(":", 1)
            autorise = bd["utilisateurs"].get(user) == mdp
        else:
            user = texte
            autorise = False

        bd["journaux"].append({
            "date": datetime.now().strftime("%Y-%m-%d %H:%M:%S"),
            "utilisateur": user,
            "statut": "AUTORISE" if autorise else "REFUSE",
        })

        sauvegarder_bd(bd)
        return autorise


# --- PARTIE BLUETOOTH (tâche de fond) ---
async def boucle_ble():
    while True:
        try:
            print(f"[BLE] Recherche de {DEVICE_NAME}...")
            device = await BleakScanner.find_device_by_filter(
                lambda d, adv: (
                    adv.local_name == DEVICE_NAME
                    and SERVICE_UUID in adv.service_uuids
                ),
                timeout=5.0,
            )

            if device is None:
                await asyncio.sleep(2)
                continue

            print(f"[BLE] Connexion a {device.name} [{device.address}]...")
            demande_recue = None

            def on_auth_request(characteristic, data):
                nonlocal demande_recue
                demande_recue = data.decode("utf-8").strip()

            async with BleakClient(device) as client:
                print(f"[BLE] Connecte a {device.address} !")
                await client.start_notify(AUTH_REQ_UUID, on_auth_request)

                while client.is_connected:
                    if demande_recue is not None:
                        texte = demande_recue
                        demande_recue = None

                        ok = verifier_et_journaliser(texte)
                        reponse = 1 if ok else 0

                        await client.write_gatt_char(
                            AUTH_RES_UUID,
                            bytes([reponse]),
                            response=True,
                        )
                        print(f"[BLE] Demande '{texte}' -> {'AUTORISE' if ok else 'REFUSE'}")

                    await asyncio.sleep(0.1)

            print("[BLE] Deconnecte de l'ESP32.")
        except (BleakError, OSError, asyncio.TimeoutError) as error:
            print(f"[BLE] Erreur : {error}")

        await asyncio.sleep(2)


def demarrer_ble():
    loop = asyncio.new_event_loop()
    asyncio.set_event_loop(loop)
    loop.run_until_complete(boucle_ble())


# --- PARTIE SERVEUR WEB FLASK ---
@app.route("/")
def index():
    with verrou_bd:
        bd = charger_bd()
    message = request.args.get("msg", "")
    erreur = request.args.get("err", "")
    journaux_recents = list(reversed(bd.get("journaux", [])))
    return render_template(
        "index.html",
        utilisateurs=bd.get("utilisateurs", {}),
        journaux=journaux_recents,
        message=message,
        erreur=erreur,
    )


@app.route("/ajouter", methods=["POST"])
def ajouter_utilisateur():
    user = request.form.get("utilisateur", "").strip()
    mdp = request.form.get("mot_de_passe", "").strip()

    if not code_valide(user) or not code_valide(mdp):
        return redirect(url_for("index", err="Le numero et le mot de passe doivent contenir 4 a 6 chiffres."))

    with verrou_bd:
        bd = charger_bd()
        if user in bd["utilisateurs"]:
            return redirect(url_for("index", err=f"L'utilisateur {user} existe deja. Utilise la section Modifier."))

        bd["utilisateurs"][user] = mdp
        sauvegarder_bd(bd)

    return redirect(url_for("index", msg=f"Utilisateur {user} ajoute avec succes."))


@app.route("/modifier", methods=["POST"])
def modifier_utilisateur():
    user = request.form.get("utilisateur", "").strip()
    nouveau_mdp = request.form.get("nouveau_mdp", "").strip()

    if not code_valide(nouveau_mdp):
        return redirect(url_for("index", err="Le nouveau mot de passe doit contenir 4 a 6 chiffres."))

    with verrou_bd:
        bd = charger_bd()
        if user not in bd["utilisateurs"]:
            return redirect(url_for("index", err=f"Utilisateur {user} introuvable."))

        bd["utilisateurs"][user] = nouveau_mdp
        sauvegarder_bd(bd)

    return redirect(url_for("index", msg=f"Mot de passe modifie pour {user}."))


@app.route("/json")
def donnees_json():
    with verrou_bd:
        return charger_bd()


if __name__ == "__main__":
    thread_ble = threading.Thread(target=demarrer_ble, daemon=True)
    thread_ble.start()
    # debug=False evite que Flask lance le programme en double et cree deux connexions BLE
    app.run(debug=False, host="0.0.0.0", port=5000)