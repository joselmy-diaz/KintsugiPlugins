# Plugin `sqlite`

Una base de datos SQL en un archivo, con [SQLite](https://sqlite.org). Sin servidor.

```js
!# import "sqlite"
var db = sqlite.open("./data/shop.db");
sqlite.script(db, "CREATE TABLE IF NOT EXISTS items (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE, price REAL)");
var made = sqlite.run(db, "INSERT INTO items (name, price) VALUES (?, ?)", ["Pan", 1.5]);
if (!made.ok) { throw made.code == "unique" ? "Ya existe" : made.error; }
var cheap = sqlite.run(db, "SELECT * FROM items WHERE price < :max", {max: 5}).rows;     // [{id, name, price}]
```

| Función | Hace |
|---|---|
| `sqlite.open(path, {readonly, timeout})` | Abre la base, y la crea si falta. `null` si no se puede. `timeout`: los segundos que espera si otro programa está escribiendo (5). `":memory:"`: sin archivo |
| `sqlite.run(db, sql, values)` | Una orden: `{ok, rows, changes, id, code, error}`. `id` es el de la última fila añadida; `code`, `"unique"`, `"constraint"`, `"busy"` o `"error"` |
| `sqlite.script(db, sql)` | Varias órdenes separadas por `;`, sin valores: `{ok, code, error}`. Se para en la primera que falla |
| `sqlite.close(db)` | La cierra. Al terminar el programa se cierran solas |

- **Los valores van siempre aparte**, nunca pegados al SQL: así un texto de fuera no puede ser una orden.
- Con `?`, una lista; con `:name`, un objeto. **Un `null` se pierde en una lista escrita (`[1, null]`)**: con nombres no
  hay problema, y el que falta es `null`.
- `true` y `false` se guardan como 1 y 0. Una lista o un objeto, con `to_json`. Los bytes (`BLOB`) se leen en base64.
- Varios cambios que van juntos: `BEGIN IMMEDIATE`, y al final `COMMIT` o `ROLLBACK`, con `sqlite.run`.
- Las llamadas no llevan `await`: el programa espera.
- La base se abre en modo WAL, con las claves foráneas activas, y solo la lee el usuario que la crea. Mientras está abierta
  tiene al lado `-wal` y `-shm`: no los borres. Para copiarla sin cerrarla:
  `sqlite.run(db, "VACUUM INTO ?", [to])`, con la ruta entera.

Vale en los módulos de una web (`!# permission files.write "./data"`), que solo ven sus carpetas. No vale en el demonio.
