import os, sqlite3, secrets
from datetime import datetime
from functools import wraps
from flask import Flask, request, jsonify, render_template, session, redirect, url_for, flash
from dotenv import load_dotenv

load_dotenv()
app = Flask(__name__)
app.secret_key = os.getenv("FLASK_SECRET_KEY", "change-this-development-secret")
DB = os.getenv("DATABASE_PATH", "lab_tracker.db")
ADMIN_PASSWORD = os.getenv("ADMIN_PASSWORD", "ChangeMe123!")
DEVICE_TOKEN = os.getenv("DEVICE_API_TOKEN", "ChangeDeviceToken!")
DEVICE_ID = os.getenv("DEVICE_ID", "LAB_DEVICE_01")

def db():
    con=sqlite3.connect(DB)
    con.row_factory=sqlite3.Row
    con.execute("PRAGMA foreign_keys=ON")
    return con

def init_db():
    with db() as c:
        c.executescript("""
        CREATE TABLE IF NOT EXISTS students(
          id INTEGER PRIMARY KEY AUTOINCREMENT,
          student_code TEXT UNIQUE NOT NULL,
          name TEXT NOT NULL,
          rfid_uid TEXT UNIQUE NOT NULL,
          active INTEGER NOT NULL DEFAULT 1,
          created_at TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS equipment(
          id INTEGER PRIMARY KEY AUTOINCREMENT,
          equipment_code TEXT UNIQUE NOT NULL,
          name TEXT NOT NULL,
          rfid_uid TEXT UNIQUE NOT NULL,
          active INTEGER NOT NULL DEFAULT 1,
          created_at TEXT NOT NULL
        );
        CREATE TABLE IF NOT EXISTS transactions(
          id INTEGER PRIMARY KEY AUTOINCREMENT,
          student_id INTEGER NOT NULL REFERENCES students(id),
          equipment_id INTEGER NOT NULL REFERENCES equipment(id),
          issue_time TEXT NOT NULL,
          return_time TEXT,
          status TEXT NOT NULL CHECK(status IN ('ISSUED','RETURNED'))
        );
        CREATE UNIQUE INDEX IF NOT EXISTS one_open_issue_per_equipment
          ON transactions(equipment_id) WHERE status='ISSUED';
        CREATE TABLE IF NOT EXISTS scan_sessions(
          session_id TEXT PRIMARY KEY,
          operation TEXT NOT NULL CHECK(operation IN ('ISSUE','RETURN')),
          state TEXT NOT NULL,
          student_id INTEGER,
          result_message TEXT DEFAULT '',
          device_id TEXT,
          created_at TEXT NOT NULL,
          updated_at TEXT NOT NULL
        );
        """)
        now=datetime.now().isoformat(timespec="seconds")
        # Initial records transcribed from the user's handwritten list.
        seeds=[
          ("student","S1","Student S1","EA187D05"),
          ("student","S2","Student S2","D6BF7C05"),
          ("equipment","E1","Equipment E1","0A1A8F04"),
          ("equipment","E2","Equipment E2","0C1E9504"),
        ]
        for typ,code,name,uid in seeds:
            table="students" if typ=="student" else "equipment"
            codecol="student_code" if typ=="student" else "equipment_code"
            c.execute(f"INSERT OR IGNORE INTO {table}({codecol},name,rfid_uid,active,created_at) VALUES(?,?,?,1,?)",(code,name,uid,now))

def logged_in(f):
    @wraps(f)
    def inner(*a,**kw):
        if not session.get("admin"): return redirect(url_for("login"))
        return f(*a,**kw)
    return inner

def device_auth():
    return (request.headers.get("Authorization","")==f"Bearer {DEVICE_TOKEN}"
            and request.headers.get("X-Device-ID")==DEVICE_ID)

def norm_uid(uid):
    return "".join(ch for ch in str(uid or "").upper() if ch not in " :-").strip()

@app.route("/login", methods=["GET","POST"])
def login():
    if request.method=="POST":
        if request.form.get("password")==ADMIN_PASSWORD:
            session["admin"]=True
            return redirect(url_for("index"))
        flash("Incorrect password.")
    return render_template("login.html")

@app.get("/logout")
def logout():
    session.clear()
    return redirect(url_for("login"))

@app.get("/")
@logged_in
def index():
    return render_template("index.html")

@app.get("/api/dashboard")
@logged_in
def dashboard():
    with db() as c:
        total=c.execute("SELECT COUNT(*) n FROM equipment WHERE active=1").fetchone()["n"]
        occupied=c.execute("SELECT COUNT(*) n FROM transactions t JOIN equipment e ON e.id=t.equipment_id WHERE t.status='ISSUED' AND e.active=1").fetchone()["n"]
        students=c.execute("SELECT COUNT(*) n FROM students WHERE active=1").fetchone()["n"]
        recent=c.execute("""SELECT t.id,s.student_code,s.name student_name,e.equipment_code,e.name equipment_name,t.issue_time,t.return_time,t.status
          FROM transactions t JOIN students s ON s.id=t.student_id JOIN equipment e ON e.id=t.equipment_id
          ORDER BY t.id DESC LIMIT 15""").fetchall()
        occupied_rows=c.execute("""SELECT e.id,e.equipment_code,e.name,e.rfid_uid,s.student_code,s.name student_name,t.issue_time
          FROM transactions t JOIN equipment e ON e.id=t.equipment_id JOIN students s ON s.id=t.student_id
          WHERE t.status='ISSUED' ORDER BY t.issue_time DESC""").fetchall()
        active_sess=c.execute("""SELECT ss.*, s.student_code, s.name AS student_name
          FROM scan_sessions ss LEFT JOIN students s ON s.id=ss.student_id
          WHERE ss.state IN ('WAIT_STUDENT','WAIT_EQUIPMENT')
          ORDER BY ss.created_at DESC LIMIT 1""").fetchone()
    return jsonify(total=total,occupied=occupied,available=total-occupied,students=students,
                   device_id=DEVICE_ID,
                   active_session=(dict(active_sess) if active_sess else None),
                   recent=[dict(x) for x in recent],occupied_items=[dict(x) for x in occupied_rows])

@app.get("/api/transactions")
@logged_in
def all_transactions():
    with db() as c:
        rows=c.execute("""SELECT t.id,s.student_code,s.name student_name,e.equipment_code,e.name equipment_name,t.issue_time,t.return_time,t.status
          FROM transactions t JOIN students s ON s.id=t.student_id JOIN equipment e ON e.id=t.equipment_id
          ORDER BY t.id DESC LIMIT 200""").fetchall()
    return jsonify(transactions=[dict(x) for x in rows])

@app.get("/api/records")
@logged_in
def records():
    with db() as c:
        students=c.execute("""SELECT s.*,
          (SELECT COUNT(*) FROM transactions t WHERE t.student_id=s.id AND t.status='ISSUED') AS open_loans
          FROM students s ORDER BY s.id DESC""").fetchall()
        equipment=c.execute("""SELECT e.*,
          t.issue_time AS issued_at,
          st.student_code AS borrower_code,
          st.name AS borrower_name
          FROM equipment e
          LEFT JOIN transactions t ON t.equipment_id=e.id AND t.status='ISSUED'
          LEFT JOIN students st ON st.id=t.student_id
          ORDER BY e.id DESC""").fetchall()
    return jsonify(students=[dict(x) for x in students],equipment=[dict(x) for x in equipment])

@app.post("/api/records/<kind>")
@logged_in
def add_record(kind):
    if kind not in ("students","equipment"): return jsonify(error="Invalid record type"),400
    d=request.get_json(force=True)
    code=(d.get("code") or "").strip().upper()
    name=(d.get("name") or "").strip()
    uid=norm_uid(d.get("uid"))
    if not code or not name or not uid: return jsonify(error="Code, name and RFID UID are required"),400
    now=datetime.now().isoformat(timespec="seconds")
    codecol="student_code" if kind=="students" else "equipment_code"
    try:
        with db() as c:
            c.execute(f"INSERT INTO {kind}({codecol},name,rfid_uid,active,created_at) VALUES(?,?,?,1,?)",(code,name,uid,now))
        return jsonify(ok=True)
    except sqlite3.IntegrityError:
        return jsonify(error="That ID or RFID UID is already registered."),409

@app.put("/api/records/<kind>/<int:rid>")
@logged_in
def edit_record(kind,rid):
    if kind not in ("students","equipment"): return jsonify(error="Invalid record type"),400
    d=request.get_json(force=True)
    code=(d.get("code") or "").strip().upper(); name=(d.get("name") or "").strip(); uid=norm_uid(d.get("uid"))
    if not code or not name or not uid: return jsonify(error="All fields are required"),400
    codecol="student_code" if kind=="students" else "equipment_code"
    try:
        with db() as c:
            c.execute(f"UPDATE {kind} SET {codecol}=?,name=?,rfid_uid=? WHERE id=?",(code,name,uid,rid))
        return jsonify(ok=True)
    except sqlite3.IntegrityError:
        return jsonify(error="That ID or RFID UID is already registered."),409

@app.post("/api/records/<kind>/<int:rid>/toggle")
@logged_in
def toggle_record(kind,rid):
    if kind not in ("students","equipment"): return jsonify(error="Invalid record type"),400
    with db() as c:
        row=c.execute(f"SELECT active FROM {kind} WHERE id=?",(rid,)).fetchone()
        if not row: return jsonify(error="Record not found"),404
        # Preserve the ability to complete an outstanding return.
        if row["active"] and kind=="equipment":
            open_tx=c.execute("SELECT 1 FROM transactions WHERE equipment_id=? AND status='ISSUED'",(rid,)).fetchone()
            if open_tx: return jsonify(error="Return this equipment before deactivating it."),409
        if row["active"] and kind=="students":
            open_tx=c.execute("SELECT 1 FROM transactions WHERE student_id=? AND status='ISSUED'",(rid,)).fetchone()
            if open_tx: return jsonify(error="This student has equipment on loan. Complete the return before deactivating the student."),409
        c.execute(f"UPDATE {kind} SET active=? WHERE id=?",(0 if row["active"] else 1,rid))
    return jsonify(ok=True)

@app.post("/api/equipment/<int:eid>/return")
@logged_in
def admin_return_equipment(eid):
    now=datetime.now().isoformat(timespec="seconds")
    with db() as c:
        c.execute("BEGIN IMMEDIATE")
        open_tx=c.execute("SELECT id FROM transactions WHERE equipment_id=? AND status='ISSUED'",(eid,)).fetchone()
        if not open_tx:
            return jsonify(error="This equipment is not currently issued."),409
        c.execute("UPDATE transactions SET status='RETURNED',return_time=? WHERE id=?",(now,open_tx["id"]))
    return jsonify(ok=True,message="Equipment marked as returned.")

@app.post("/api/scan/start")
@logged_in
def start_scan():
    d=request.get_json(force=True); op=(d.get("operation") or "").upper()
    if op not in ("ISSUE","RETURN"): return jsonify(error="Choose ISSUE or RETURN"),400
    sid=secrets.token_hex(8); now=datetime.now().isoformat(timespec="seconds")
    with db() as c:
        # One active scan session per device at a time.
        active=c.execute("SELECT session_id FROM scan_sessions WHERE state IN ('WAIT_STUDENT','WAIT_EQUIPMENT') ORDER BY created_at DESC LIMIT 1").fetchone()
        if active: return jsonify(error="A scan session is already active. Finish or cancel it first."),409
        c.execute("INSERT INTO scan_sessions(session_id,operation,state,device_id,created_at,updated_at) VALUES(?,?, 'WAIT_STUDENT',?,?,?)",(sid,op,DEVICE_ID,now,now))
    return jsonify(ok=True,session_id=sid,operation=op,state="WAIT_STUDENT")

@app.post("/api/scan/cancel")
@logged_in
def cancel_scan():
    sid=(request.get_json(force=True).get("session_id") or "")
    with db() as c:
        c.execute("UPDATE scan_sessions SET state='CANCELLED',updated_at=? WHERE session_id=? AND state IN ('WAIT_STUDENT','WAIT_EQUIPMENT')",(datetime.now().isoformat(timespec="seconds"),sid))
    return jsonify(ok=True)

@app.get("/api/scan/status")
@logged_in
def scan_status():
    sid=request.args.get("session_id","")
    with db() as c:
        row=c.execute("""SELECT ss.*, s.student_code, s.name AS student_name
          FROM scan_sessions ss LEFT JOIN students s ON s.id=ss.student_id
          WHERE ss.session_id=?""",(sid,)).fetchone()
    return (jsonify(dict(row)) if row else (jsonify(error="Session not found"),404))

@app.get("/api/device/commands")
def device_commands():
    if not device_auth(): return jsonify(error="Unauthorized device"),401
    sid=request.args.get("session_id","")
    with db() as c:
        if sid:
            row=c.execute("SELECT * FROM scan_sessions WHERE session_id=?",(sid,)).fetchone()
        else:
            row=c.execute("SELECT * FROM scan_sessions WHERE state IN ('WAIT_STUDENT','WAIT_EQUIPMENT') ORDER BY created_at DESC LIMIT 1").fetchone()
    if not row: return jsonify(command="NONE",session_id="")
    state=row["state"]
    if state=="WAIT_STUDENT": cmd="SCAN_STUDENT"
    elif state=="WAIT_EQUIPMENT": cmd="SCAN_EQUIPMENT"
    elif state=="CANCELLED": cmd="CANCEL"
    elif state=="REJECTED": cmd="REJECTED"
    else: cmd="NONE"
    return jsonify(command=cmd,operation=row["operation"],session_id=row["session_id"],message=row["result_message"] or "")

@app.post("/api/device/scan")
def device_scan():
    if not device_auth(): return jsonify(error="Unauthorized device"),401
    d=request.get_json(force=True)
    sid=d.get("session_id",""); typ=(d.get("scan_type") or "").upper(); uid=norm_uid(d.get("rfid_uid"))
    if typ not in ("STUDENT","EQUIPMENT") or not uid:
        return jsonify(
            success=False,
            status="REJECTED",
            student_verified=False,
            equipment_verified=False,
            access_granted=False,
            message="Invalid scan data"
        ), 400
    now=datetime.now().isoformat(timespec="seconds")
    with db() as c:
        c.execute("BEGIN IMMEDIATE")
        sess=c.execute("SELECT * FROM scan_sessions WHERE session_id=?",(sid,)).fetchone()
        if not sess or sess["state"] not in ("WAIT_STUDENT","WAIT_EQUIPMENT"):
            return jsonify(
                success=False,
                status="REJECTED",
                student_verified=False,
                equipment_verified=False,
                access_granted=False,
                message="Session is no longer active"
            ), 409

        if typ=="STUDENT":
            if sess["state"]!="WAIT_STUDENT":
                return jsonify(
                    success=False,
                    status="REJECTED",
                    student_verified=True,
                    equipment_verified=False,
                    access_granted=False,
                    message="Equipment scan expected"
                ), 409
            student=c.execute("SELECT * FROM students WHERE rfid_uid=? AND active=1",(uid,)).fetchone()
            if not student:
                return jsonify(
                    success=False,
                    status="REJECTED",
                    student_verified=False,
                    equipment_verified=False,
                    access_granted=False,
                    message="Student card not registered"
                )
            c.execute("UPDATE scan_sessions SET student_id=?,state='WAIT_EQUIPMENT',updated_at=? WHERE session_id=?",(student["id"],now,sid))
            return jsonify(
                success=True,
                status="SUCCESS",
                student_verified=True,
                equipment_verified=False,
                access_granted=False,
                command="SCAN_EQUIPMENT",
                next_command="SCAN_EQUIPMENT",
                student_name=student["name"],
                message="Student identified"
            )

        # Equipment Scan Phase
        if sess["state"]!="WAIT_EQUIPMENT":
            return jsonify(
                success=False,
                status="REJECTED",
                student_verified=False,
                equipment_verified=False,
                access_granted=False,
                message="Student scan expected"
            ), 409

        student=c.execute("SELECT * FROM students WHERE id=? AND active=1",(sess["student_id"],)).fetchone()
        if not student:
            return jsonify(
                success=False,
                status="REJECTED",
                student_verified=False,
                equipment_verified=False,
                access_granted=False,
                message="Student not registered"
            )

        equipment=c.execute("SELECT * FROM equipment WHERE rfid_uid=? AND active=1",(uid,)).fetchone()
        if not equipment:
            # Keep session in WAIT_EQUIPMENT so the student stays verified for another scan attempt
            c.execute("UPDATE scan_sessions SET result_message=?,updated_at=? WHERE session_id=?",("Equipment not registered",now,sid))
            return jsonify(
                success=False,
                status="REJECTED",
                student_verified=True,
                equipment_verified=False,
                access_granted=False,
                command="SCAN_EQUIPMENT",
                next_command="SCAN_EQUIPMENT",
                message="Equipment not registered"
            )

        if sess["operation"]=="ISSUE":
            open_tx=c.execute("SELECT id FROM transactions WHERE equipment_id=? AND status='ISSUED'",(equipment["id"],)).fetchone()
            if open_tx:
                msg="Equipment is already occupied"
            else:
                c.execute("INSERT INTO transactions(student_id,equipment_id,issue_time,status) VALUES(?,?,?,'ISSUED')",(student["id"],equipment["id"],now))
                msg="Equipment issued"
        else:
            open_tx=c.execute("SELECT id,student_id FROM transactions WHERE equipment_id=? AND status='ISSUED'",(equipment["id"],)).fetchone()
            if not open_tx:
                msg="Equipment is not currently issued"
            elif open_tx["student_id"]!=student["id"]:
                msg="This equipment is issued to another student"
            else:
                c.execute("UPDATE transactions SET status='RETURNED',return_time=? WHERE id=?",(now,open_tx["id"]))
                msg="Equipment returned"

        is_granted = msg in ("Equipment issued","Equipment returned")
        state = "SUCCESS" if is_granted else "REJECTED"
        
        if is_granted:
            c.execute("UPDATE scan_sessions SET state=?,result_message=?,updated_at=? WHERE session_id=?",(state,msg,now,sid))
        else:
            # Keep student verified in WAIT_EQUIPMENT if equipment is occupied/rejected
            c.execute("UPDATE scan_sessions SET result_message=?,updated_at=? WHERE session_id=?",(msg,now,sid))

        return jsonify(
            success=is_granted,
            status=state,
            student_verified=True,
            equipment_verified=True,
            access_granted=is_granted,
            message=msg,
            command=("SUCCESS" if is_granted else "SCAN_EQUIPMENT")
        )

@app.get("/health")
def health(): return jsonify(ok=True)

if __name__=="__main__":
    init_db()
    app.run(host="0.0.0.0",port=int(os.getenv("PORT","5000")),debug=False)