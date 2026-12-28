<?php
/**
 * IOT Broadcast Server - single-file, pure PHP (PHP 7.4+ / 8.x, PDO MySQL).
 *
 * Deploy this one file on any number of web servers (Apache/Nginx/IIS/`php -S`) over HTTP or HTTPS.
 * Point every instance at the SAME MySQL database: managers and devices may then talk to any server
 * and still reach each other. Tables are created automatically on the first `ping`.
 *
 * All requests:  server.php?action=<name>      Auth header: X-Api-Key: <key>   Responses: JSON
 *
 *   ping                 (no auth)  health check used by discovery; returns 'peers' (other servers on the same DB)
 *   Device API (DEVICE_KEY):
 *     heartbeat          POST json {device_id, tag, firmware, local_ip, platform, voltage, current,
 *                                   plugins:[{name, version, status, message, telemetry{}}]}
 *                        -> {tag, poll_interval, commands:[{id, type, firmware{...} | plugin{...}}]}
 *     fw_chunk           GET  id, offset, length   -> raw firmware bytes
 *     plugin_chunk       GET  id, offset, length   -> raw plugin bytes
 *     progress           POST json {device_id, command_id, stage, percent, message, firmware | plugin, version}
 *   Manager API (MANAGER_KEY):
 *     devices            GET  -> {devices:[...]}
 *     firmwares          GET  -> {firmwares:[...]}
 *     upload_firmware    POST raw bytes, query: name, version  -> {firmware_id, size, crc32}
 *     upgrade            POST json {device_ids:[...], firmware_id, method, params:{low_voltage_limit: 11.5, ...}}
 *                        method = one of the upgrade_methods the device reports (depends on its platform),
 *                        e.g. flash | ab | exe-swap (Windows) | exec-replace (Linux/macOS)
 *                        (params are optional firmware parameters applied by the device after the install)
 *     uninstall          POST json {device_ids:[...]}
 *     plugins            GET  -> {plugins:[...]}  (uploaded plugin packages; purged_at > 0 = bytes removed)
 *
 * Package bytes (firmware / plugins) are deleted automatically once every targeted device has finished
 * downloading them; only the metadata row is kept. The manager uploads a fresh copy for each install.
 *     upload_plugin      POST raw bytes, query: name, version, platform  -> {plugin_id, size, crc32}
 *     install_plugin     POST json {device_ids:[...], plugin_id}
 *     remove_plugin      POST json {device_ids:[...], name}
 *     set_tag            POST json {device_id, tag}
 *     delete_device      POST json {device_id}
 *   Simulated device console (the device's own console output + built-in device commands, no OS shell):
 *     console_open       GET  device_id                -> {last_id}   (manager; keeps the session alive 60 s)
 *     console_read       GET  device_id, after         -> {lines:[{id,text}], online}  (manager)
 *     console_send       POST json {device_id, command}  (manager)
 *     console_sync       POST json {device_id, lines:[text]} -> {active, commands:[text]}  (device, short long-poll)
 */

// ----------------------------------------------------------------------------- configuration
// Every value can be overridden with an environment variable (the IOT_* name passed to cfg()).

/**
 * Reads a configuration value from the environment.
 * @param string $name    environment variable name (e.g. IOT_DB_HOST)
 * @param mixed  $default value used when the variable is unset or empty
 * @return mixed the environment string, or $default
 */
function cfg(string $name, $default)
{
	$v = getenv($name);
	return ($v === false || $v === '') ? $default : $v;
}

// MySQL connection settings. All server instances must use the same database.
define('DB_HOST', cfg('IOT_DB_HOST', '127.0.0.1'));
define('DB_PORT', (int)cfg('IOT_DB_PORT', 3306));
define('DB_NAME', cfg('IOT_DB_NAME', 'iot'));
define('DB_USER', cfg('IOT_DB_USER', 'iot'));
define('DB_PASS', cfg('IOT_DB_PASS', 'iot_password'));
// Shared secrets sent in the X-Api-Key header: managers use MANAGER_KEY, devices DEVICE_KEY.
define('MANAGER_KEY', cfg('IOT_MANAGER_KEY', 'CHANGE_ME_MANAGER_KEY'));
define('DEVICE_KEY', cfg('IOT_DEVICE_KEY', 'CHANGE_ME_DEVICE_KEY'));
// Display name of this instance (default: host name); stored as a device's last_server and in the servers table.
define('SERVER_NAME', cfg('IOT_SERVER_NAME', php_uname('n')));
define('POLL_INTERVAL', (int)cfg('IOT_POLL_INTERVAL', 5));        // seconds between device heartbeats
define('OFFLINE_AFTER', (int)cfg('IOT_OFFLINE_AFTER', 20));       // seconds without contact => offline
define('MAX_CHUNK', 256 * 1024);                                  // max firmware bytes per fw_chunk
define('STORE_CHUNK', 512 * 1024);                                // packages are stored in pieces of this size
                                                                  // (independent of MySQL max_allowed_packet)
// Maximum size in bytes of an uploaded firmware or plugin package (default 32 MB).
define('MAX_FIRMWARE', (int)cfg('IOT_MAX_FIRMWARE', 32 * 1024 * 1024));
define('TRUST_PROXY', (bool)cfg('IOT_TRUST_PROXY', false));      // use X-Forwarded-For for client IP
// Protocol version reported by 'ping' so clients can detect incompatible servers.
define('API_VERSION', 1);

// ----------------------------------------------------------------------------- helpers
// Report all errors to the log, but never print them into a response (it would break the JSON).
error_reporting(E_ALL);
ini_set('display_errors', '0');

/**
 * Sends a JSON response and ends the request.
 * Adds 'ok' => true for status codes below 400 (false otherwise) and disables caching.
 * @param array $data response fields
 * @param int   $code HTTP status code
 * @return void never returns (calls exit)
 */
function reply(array $data, int $code = 200): void
{
	http_response_code($code);
	header('Content-Type: application/json; charset=utf-8');
	header('Cache-Control: no-store');
	echo json_encode(['ok' => $code < 400] + $data, JSON_UNESCAPED_SLASHES);
	exit;
}

/**
 * Sends an error response {ok:false, error:$message} and ends the request.
 * @param string $message error text for the client
 * @param int    $code    HTTP status code (400 by default)
 * @return void never returns
 */
function fail(string $message, int $code = 400): void
{
	reply(['error' => $message], $code);
}

// Any uncaught exception is logged and turned into a JSON HTTP 500 response. For database
// errors only the SQLSTATE is returned so connection details are not leaked to clients.
set_exception_handler(function (Throwable $e) {
	error_log('[iot] ' . $e->getMessage());
	fail('server error: ' . ($e instanceof PDOException ? 'database error (SQLSTATE ' . $e->getCode() . ')' : $e->getMessage()), 500);
});

/**
 * Returns the shared PDO connection, opening it on first use (one connection per request).
 * Errors throw PDOException, results are associative arrays, prepares are native and the
 * connect timeout is 5 s.
 * @return PDO
 */
function db(): PDO
{
	static $pdo = null;   // cached connection for the rest of this request
	if ($pdo === null) {
		$dsn = sprintf('mysql:host=%s;port=%d;dbname=%s;charset=utf8mb4', DB_HOST, DB_PORT, DB_NAME);
		$pdo = new PDO($dsn, DB_USER, DB_PASS, [
			PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
			PDO::ATTR_DEFAULT_FETCH_MODE => PDO::FETCH_ASSOC,
			PDO::ATTR_EMULATE_PREPARES => false,
			PDO::ATTR_TIMEOUT => 5,
		]);
	}
	return $pdo;
}

/**
 * Creates all tables if they do not exist and adds columns introduced by newer versions.
 * Idempotent; called by every 'ping' (discovery), so a fresh database is set up automatically.
 * @return void
 * @throws PDOException if the database user lacks CREATE/ALTER rights
 */
function ensure_schema(): void
{
	$pdo = db();
	// devices: one row per device, updated by every heartbeat/progress report.
	//  ip = public address seen by the server, local_ip = address reported by the device,
	//  fw_status/fw_progress/fw_message = state of the current firmware operation (idle, downloading, ...),
	//  state = 'active' or 'uninstalled', last_seen = unix time of the last contact (online check),
	//  last_server = SERVER_NAME of the instance that handled the last contact.
	$pdo->exec("CREATE TABLE IF NOT EXISTS devices (
		device_id     VARCHAR(64)  NOT NULL PRIMARY KEY,
		tag           VARCHAR(255) NOT NULL DEFAULT '',
		ip            VARCHAR(64)  NOT NULL DEFAULT '',
		local_ip      VARCHAR(64)  NOT NULL DEFAULT '',
		platform      VARCHAR(64)  NOT NULL DEFAULT '',
		firmware      VARCHAR(64)  NOT NULL DEFAULT '',
		fw_status     VARCHAR(32)  NOT NULL DEFAULT 'idle',
		fw_progress   TINYINT UNSIGNED NOT NULL DEFAULT 0,
		fw_message    VARCHAR(255) NOT NULL DEFAULT '',
		voltage       DOUBLE       NOT NULL DEFAULT 0,
		current       DOUBLE       NOT NULL DEFAULT 0,
		state         VARCHAR(16)  NOT NULL DEFAULT 'active',
		last_seen     BIGINT       NOT NULL DEFAULT 0,
		last_server   VARCHAR(128) NOT NULL DEFAULT '',
		created_at    BIGINT       NOT NULL DEFAULT 0
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// firmwares: metadata of uploaded firmware images. size/crc32 let the device verify its download.
	//  data is empty for new uploads (bytes live in package_chunks); older versions stored the whole image here.
	$pdo->exec("CREATE TABLE IF NOT EXISTS firmwares (
		id          INT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
		name        VARCHAR(255) NOT NULL DEFAULT '',
		version     VARCHAR(64)  NOT NULL,
		size        INT UNSIGNED NOT NULL,
		crc32       INT UNSIGNED NOT NULL,
		data        LONGBLOB     NOT NULL,
		created_at  BIGINT       NOT NULL
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// commands: queue of operations for devices (upgrade, uninstall, install_plugin, remove_plugin).
	//  firmware_id = firmwares.id for 'upgrade' or plugins.id for 'install_plugin',
	//  status = pending -> sent (delivered in a heartbeat) -> running -> done / failed, or cancelled.
	$pdo->exec("CREATE TABLE IF NOT EXISTS commands (
		id           BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
		device_id    VARCHAR(64)  NOT NULL,
		type         VARCHAR(16)  NOT NULL,
		firmware_id  INT UNSIGNED NULL,
		status       VARCHAR(16)  NOT NULL DEFAULT 'pending',
		progress     TINYINT UNSIGNED NOT NULL DEFAULT 0,
		message      VARCHAR(255) NOT NULL DEFAULT '',
		created_at   BIGINT       NOT NULL,
		updated_at   BIGINT       NOT NULL,
		INDEX idx_device_status (device_id, status)
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// servers: URLs of all server instances using this database (peer list returned by 'ping').
	$pdo->exec("CREATE TABLE IF NOT EXISTS servers (
		url        VARCHAR(255) NOT NULL PRIMARY KEY,
		name       VARCHAR(128) NOT NULL DEFAULT '',
		last_seen  BIGINT       NOT NULL DEFAULT 0
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// plugins: metadata of uploaded plugin libraries; platform = target platform (e.g. windows-x64) or 'any'.
	//  data is empty for new uploads, as for firmwares.
	$pdo->exec("CREATE TABLE IF NOT EXISTS plugins (
		id          INT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
		name        VARCHAR(64)  NOT NULL,
		version     VARCHAR(64)  NOT NULL,
		platform    VARCHAR(32)  NOT NULL DEFAULT '',
		size        INT UNSIGNED NOT NULL,
		crc32       INT UNSIGNED NOT NULL,
		data        LONGBLOB     NOT NULL,
		created_at  BIGINT       NOT NULL
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// device_plugins: plugins present on (or being installed on/removed from) each device.
	//  status = running/failed/... or a busy state (PLUGIN_BUSY_STATES), telemetry = last JSON values reported.
	$pdo->exec("CREATE TABLE IF NOT EXISTS device_plugins (
		device_id   VARCHAR(64)  NOT NULL,
		name        VARCHAR(64)  NOT NULL,
		version     VARCHAR(64)  NOT NULL DEFAULT '',
		status      VARCHAR(32)  NOT NULL DEFAULT '',
		progress    TINYINT UNSIGNED NOT NULL DEFAULT 0,
		message     VARCHAR(255) NOT NULL DEFAULT '',
		telemetry   TEXT         NULL,
		updated_at  BIGINT       NOT NULL DEFAULT 0,
		PRIMARY KEY (device_id, name)
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// package_chunks: package bytes split into STORE_CHUNK pieces, so no single INSERT/SELECT exceeds
	//  MySQL's max_allowed_packet. kind = 'firmware' or 'plugin', package_id = firmwares.id / plugins.id,
	//  seq = piece number starting at 0.
	$pdo->exec("CREATE TABLE IF NOT EXISTS package_chunks (
		kind        VARCHAR(16)  NOT NULL,
		package_id  INT UNSIGNED NOT NULL,
		seq         INT UNSIGNED NOT NULL,
		data        MEDIUMBLOB   NOT NULL,
		PRIMARY KEY (kind, package_id, seq)
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// Columns added after the first release (migrations for existing databases):
	//  commands.arg = upgrade method or plugin name, commands.stage = last stage reported by the device,
	//  devices.console_until = unix time until which the console session is open,
	//  devices.fw_params/alarms/upgrade_methods = JSON reported in heartbeats,
	//  commands.params = JSON firmware parameters sent with an upgrade.
	add_column_if_missing('commands', 'arg', "VARCHAR(128) NOT NULL DEFAULT ''");
	add_column_if_missing('commands', 'stage', "VARCHAR(32) NOT NULL DEFAULT ''");
	add_column_if_missing('devices', 'console_until', 'BIGINT NOT NULL DEFAULT 0');
	add_column_if_missing('devices', 'fw_params', 'TEXT NULL');
	add_column_if_missing('devices', 'alarms', 'TEXT NULL');
	add_column_if_missing('devices', 'upgrade_methods', 'TEXT NULL');
	add_column_if_missing('commands', 'params', 'TEXT NULL');
	// console_out: console output lines pushed by devices (console_sync), read by managers (console_read).
	$pdo->exec("CREATE TABLE IF NOT EXISTS console_out (
		id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
		device_id   VARCHAR(64)  NOT NULL,
		text        TEXT         NOT NULL,
		created_at  BIGINT       NOT NULL,
		INDEX idx_device (device_id, id)
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// console_in: console commands typed in a manager, waiting for the device; taken = 1 once delivered.
	$pdo->exec("CREATE TABLE IF NOT EXISTS console_in (
		id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
		device_id   VARCHAR(64)  NOT NULL,
		command     VARCHAR(255) NOT NULL,
		taken       TINYINT      NOT NULL DEFAULT 0,
		created_at  BIGINT       NOT NULL,
		INDEX idx_device (device_id, taken, id)
	) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
	// purged_at = unix time when the package bytes were deleted (0 = still available)
	add_column_if_missing('firmwares', 'purged_at', 'BIGINT NOT NULL DEFAULT 0');
	add_column_if_missing('plugins', 'purged_at', 'BIGINT NOT NULL DEFAULT 0');
}

// ----------------------------------------------------------------------------- package purging
// Package bytes are deleted as soon as no device still needs to download them; metadata rows are kept.
// PACKAGE_KINDS maps a package kind to its metadata table and to the command type that downloads it.
const PACKAGE_KINDS = [
	'firmware' => ['table' => 'firmwares', 'command' => 'upgrade'],
	'plugin' => ['table' => 'plugins', 'command' => 'install_plugin'],
];

/**
 * Tells whether some device may still download the package: a command of the matching type is
 * pending/sent, or running but not past the download stage, and was updated within the last day.
 * @param string $kind 'firmware' or 'plugin' (key of PACKAGE_KINDS)
 * @param int    $id   firmwares.id / plugins.id
 * @return bool true if the bytes must be kept
 */
function package_still_needed(string $kind, int $id): bool
{
	// a device silent for a day no longer blocks purging (it gets HTTP 410 and reports the install as failed)
	$stmt = db()->prepare("SELECT COUNT(*) FROM commands WHERE type = ? AND firmware_id = ? AND updated_at > ?
		AND (status IN ('pending','sent') OR (status = 'running' AND stage IN ('', 'downloading')))");
	$stmt->execute([PACKAGE_KINDS[$kind]['command'], $id, time() - 86400]);
	return (int)$stmt->fetchColumn() > 0;
}

/**
 * Deletes the bytes of a package once no device needs them any more (see package_still_needed):
 * removes its package_chunks rows, empties the legacy data column and sets purged_at.
 * The metadata row stays so lists and old commands still resolve; later downloads get HTTP 410.
 * @param string $kind 'firmware' or 'plugin'
 * @param int    $id   package id; ids <= 0 are ignored
 * @return void
 */
function purge_package(string $kind, int $id): void
{
	if ($id <= 0 || package_still_needed($kind, $id)) return;
	$table = PACKAGE_KINDS[$kind]['table'];
	db()->prepare('DELETE FROM package_chunks WHERE kind = ? AND package_id = ?')->execute([$kind, $id]);
	db()->prepare("UPDATE `$table` SET data = '', purged_at = ? WHERE id = ? AND purged_at = 0")->execute([time(), $id]);
}

// Sweeps packages that nothing needs any more (grace period covers the upload -> install gap).
// Called after each upload; also catches packages that were uploaded but never installed.
/**
 * @param int $graceSeconds only packages older than this are considered
 * @return void
 */
function purge_stale_packages(int $graceSeconds = 600): void
{
	foreach (PACKAGE_KINDS as $kind => $k) {
		$stmt = db()->prepare("SELECT id FROM `{$k['table']}` WHERE purged_at = 0 AND created_at < ?");
		$stmt->execute([time() - $graceSeconds]);
		foreach ($stmt->fetchAll(PDO::FETCH_COLUMN) as $id) purge_package($kind, (int)$id);
	}
}

// Stores a package body as STORE_CHUNK pieces; the metadata row keeps an empty data column.
// Each INSERT carries at most STORE_CHUNK bytes, so packages larger than MySQL's
// max_allowed_packet can be stored. Called inside the upload transaction.
/**
 * @param string $kind      'firmware' or 'plugin'
 * @param int    $packageId firmwares.id / plugins.id
 * @param string $data      complete package bytes
 * @return void
 */
function store_package_chunks(string $kind, int $packageId, string $data): void
{
	$ins = db()->prepare('INSERT INTO package_chunks (kind, package_id, seq, data) VALUES (?, ?, ?, ?)');
	$size = strlen($data);
	for ($seq = 0, $offset = 0; $offset < $size; ++$seq, $offset += STORE_CHUNK) {
		$piece = substr($data, $offset, STORE_CHUNK);
		$ins->bindValue(1, $kind);
		$ins->bindValue(2, $packageId, PDO::PARAM_INT);
		$ins->bindValue(3, $seq, PDO::PARAM_INT);
		$ins->bindValue(4, $piece, PDO::PARAM_LOB);
		$ins->execute();
	}
}

// Lightweight migration for databases created by an older version of this file.
/**
 * Adds a column to a table if information_schema shows it does not exist yet.
 * @param string $table      table name (trusted, from code)
 * @param string $column     column name (trusted, from code)
 * @param string $definition SQL column definition, e.g. "TEXT NULL"
 * @return void
 */
function add_column_if_missing(string $table, string $column, string $definition): void
{
	$chk = db()->prepare('SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = ? AND COLUMN_NAME = ?');
	$chk->execute([$table, $column]);
	if ((int)$chk->fetchColumn() === 0) db()->exec("ALTER TABLE `$table` ADD COLUMN `$column` $definition");
}

// Plugin states meaning an install/remove operation is in progress; heartbeats must not overwrite them.
const PLUGIN_BUSY_STATES = ['pending', 'downloading', 'verifying', 'installing', 'removing'];

/**
 * Plugin name rule: 1-64 chars, starts with a letter/digit, then letters, digits, '_', '.', '-'.
 * @param string $name
 * @return bool
 */
function valid_plugin_name(string $name): bool
{
	return (bool)preg_match('/^[A-Za-z0-9][A-Za-z0-9_.\-]{0,63}$/', $name);
}

/**
 * Platform rule: 'any' or <os>-<arch> with os windows|linux|macos and arch x64|x86|arm64|arm|universal.
 * @param string $p
 * @return bool
 */
function valid_platform(string $p): bool
{
	return $p === 'any' || (bool)preg_match('/^(windows|linux|macos)-(x64|x86|arm64|arm|universal)$/', $p);
}

/**
 * Authenticates the request: the X-Api-Key header (or ?key=) must equal $expected
 * (constant-time comparison). Fails with HTTP 401 otherwise. On success this instance
 * registers itself in the servers table (register_self).
 * @param string $expected MANAGER_KEY or DEVICE_KEY
 * @return void
 */
function require_key(string $expected): void
{
	$key = $_SERVER['HTTP_X_API_KEY'] ?? ($_GET['key'] ?? '');
	if (!is_string($key) || !hash_equals($expected, $key)) fail('unauthorized', 401);
	register_self();
}

// URL under which the caller reached this server instance (used to advertise peers).
// Built from the Host header (validated as host[:port] or [ipv6][:port]), HTTPS flag and script path.
// Returns '' when the Host header looks invalid, so nothing bogus is stored.
function self_url(): string
{
	$host = (string)($_SERVER['HTTP_HOST'] ?? '');
	if (!preg_match('/^[A-Za-z0-9.\-]+(:\d{1,5})?$|^\[[0-9A-Fa-f:.]+\](:\d{1,5})?$/', $host)) return '';
	$https = !empty($_SERVER['HTTPS']) && strtolower((string)$_SERVER['HTTPS']) !== 'off';
	$path = (string)($_SERVER['SCRIPT_NAME'] ?? '/server.php');
	return ($https ? 'https://' : 'http://') . $host . $path;
}

/**
 * True for localhost, ::1 and 127.x.x.x (brackets around IPv6 are ignored).
 * @param string $host host name or IP address
 * @return bool
 */
function is_loopback_host(string $host): bool
{
	$host = strtolower(trim($host, '[]'));
	return $host === 'localhost' || $host === '::1' || strncmp($host, '127.', 4) === 0;
}

// Remember this server's URL; only called for authenticated requests so peers cannot be injected anonymously.
// last_seen is written at most once a minute per URL to keep heartbeats from hammering the row.
function register_self(): void
{
	$url = self_url();
	if ($url === '' || strlen($url) > 255) return;
	try {
		$now = time();
		db()->prepare('INSERT INTO servers (url, name, last_seen) VALUES (?, ?, ?)
			ON DUPLICATE KEY UPDATE name = VALUES(name), last_seen = IF(last_seen < ? - 60, VALUES(last_seen), last_seen)')
			->execute([$url, SERVER_NAME, $now, $now]);
	} catch (PDOException $e) {
		// tables are created on the first ping; ignore until then
	}
}

/**
 * Lists the URLs of server instances seen within the last day (newest first, max 32).
 * Loopback URLs (localhost/127.x) are only returned to callers that are themselves on this
 * machine: for a remote caller they would point at the caller's own host, not at this server.
 * @return string[]
 */
function peer_urls(): array
{
	$remoteIsLocal = is_loopback_host((string)($_SERVER['REMOTE_ADDR'] ?? ''));
	$rows = db()->query('SELECT url FROM servers WHERE last_seen > ' . (time() - 86400) . ' ORDER BY last_seen DESC LIMIT 32')
		->fetchAll(PDO::FETCH_COLUMN);
	$out = [];
	foreach ($rows as $url) {
		$host = (string)parse_url($url, PHP_URL_HOST);
		if (!$remoteIsLocal && is_loopback_host($host)) continue;   // useless for remote callers
		$out[] = $url;
	}
	return $out;
}

/**
 * Fails with HTTP 405 unless the request uses the given HTTP method.
 * @param string $method e.g. 'POST'
 * @return void
 */
function require_method(string $method): void
{
	if (($_SERVER['REQUEST_METHOD'] ?? 'GET') !== $method) fail("use HTTP $method", 405);
}

/**
 * Decodes the request body as a JSON object; fails with HTTP 400 if it is not one.
 * @return array
 */
function json_body(): array
{
	$data = json_decode(file_get_contents('php://input'), true);
	if (!is_array($data)) fail('invalid JSON body');
	return $data;
}

/**
 * Truncates a string to $max characters (UTF-8 aware when mbstring is available, else bytes).
 * @param string $s
 * @param int    $max
 * @return string
 */
function clip(string $s, int $max): string
{
	return function_exists('mb_substr') ? mb_substr($s, 0, $max, 'UTF-8') : substr($s, 0, $max);
}

/**
 * Reads a scalar field from an array as a trimmed, length-limited string.
 * @param array  $a   source (JSON body or $_GET)
 * @param string $k   key
 * @param int    $max maximum length in characters
 * @return string '' if the key is missing or not a scalar
 */
function str_field(array $a, string $k, int $max = 255): string
{
	$v = $a[$k] ?? '';
	if (!is_scalar($v)) return '';
	return clip(trim((string)$v), $max);
}

/**
 * Device id rule: 1-64 chars of letters, digits, '_', '.', ':' or '-'.
 * @param string $id
 * @return bool
 */
function valid_device_id(string $id): bool
{
	return (bool)preg_match('/^[A-Za-z0-9_.:\-]{1,64}$/', $id);
}

/**
 * Returns the caller's IP: the first X-Forwarded-For entry when TRUST_PROXY is enabled
 * (only safe behind a trusted reverse proxy), otherwise REMOTE_ADDR.
 * @return string
 */
function client_ip(): string
{
	if (TRUST_PROXY && !empty($_SERVER['HTTP_X_FORWARDED_FOR'])) {
		return trim(explode(',', $_SERVER['HTTP_X_FORWARDED_FOR'])[0]);
	}
	return $_SERVER['REMOTE_ADDR'] ?? '';
}

/**
 * Extracts the 'device_ids' array from a manager request, keeping only valid, distinct ids.
 * Fails with HTTP 400 if the list is missing/empty or contains no valid id.
 * @param array $body decoded JSON body
 * @return string[]
 */
function device_ids(array $body): array
{
	$ids = $body['device_ids'] ?? [];
	if (!is_array($ids) || !$ids) fail('device_ids required');
	$out = [];
	foreach ($ids as $id) {
		if (is_string($id) && valid_device_id($id)) $out[] = $id;
	}
	if (!$out) fail('no valid device_ids');
	return array_values(array_unique($out));
}

// Cancels open commands of a device; optionally only of the given types (and plugin name).
// "Open" = pending, sent or running. Used so a new command replaces an older one of the same kind.
/**
 * @param string      $deviceId
 * @param array|null  $types command types to cancel, null = all types
 * @param string|null $arg   only commands with this arg (plugin name), null = any
 * @return void
 */
function cancel_open_commands(string $deviceId, ?array $types = null, ?string $arg = null): void
{
	$sql = "UPDATE commands SET status='cancelled', updated_at=? WHERE device_id=? AND status IN ('pending','sent','running')";
	$args = [time(), $deviceId];
	if ($types) {
		$sql .= ' AND type IN (' . implode(',', array_fill(0, count($types), '?')) . ')';
		$args = array_merge($args, $types);
	}
	if ($arg !== null) {
		$sql .= ' AND arg = ?';
		$args[] = $arg;
	}
	db()->prepare($sql)->execute($args);
}

// Applies the plugin list reported in a heartbeat. Rows with an operation in flight keep their status.
// Telemetry and updated_at are always refreshed; version/message/status only when not busy.
// At most 32 plugins are accepted, telemetry over 4000 bytes is dropped, and rows for plugins the
// device no longer reports are deleted (unless busy or failed, so errors stay visible).
/**
 * @param string $deviceId
 * @param array  $reported 'plugins' array from the heartbeat body
 * @param int    $now      current unix time
 * @return void
 */
function sync_device_plugins(string $deviceId, array $reported, int $now): void
{
	$pdo = db();
	// SQL list literal of the busy states, e.g. 'pending','downloading',... (constant values, safe to inline)
	$busy = "'" . implode("','", PLUGIN_BUSY_STATES) . "'";
	$up = $pdo->prepare("INSERT INTO device_plugins (device_id, name, version, status, progress, message, telemetry, updated_at)
		VALUES (?, ?, ?, ?, 100, ?, ?, ?)
		ON DUPLICATE KEY UPDATE telemetry = VALUES(telemetry), updated_at = VALUES(updated_at),
			version = IF(status IN ($busy), version, VALUES(version)),
			message = IF(status IN ($busy), message, VALUES(message)),
			progress = IF(status IN ($busy), progress, 100),
			status = IF(status IN ($busy), status, VALUES(status))");
	$names = [];   // valid plugin names reported in this heartbeat
	foreach (array_slice($reported, 0, 32) as $p) {
		if (!is_array($p)) continue;
		$name = str_field($p, 'name', 64);
		if (!valid_plugin_name($name)) continue;
		$telemetry = isset($p['telemetry']) && is_array($p['telemetry']) ? json_encode($p['telemetry'], JSON_UNESCAPED_SLASHES) : null;
		if ($telemetry !== null && strlen($telemetry) > 4000) $telemetry = null;
		$up->execute([$deviceId, $name, str_field($p, 'version', 64), str_field($p, 'status', 32) ?: 'running',
			str_field($p, 'message'), $telemetry, $now]);
		$names[] = $name;
	}
	// plugins the device no longer reports (and that are not being installed/removed) are gone
	$sql = "DELETE FROM device_plugins WHERE device_id = ? AND status NOT IN ($busy, 'failed')";
	$args = [$deviceId];
	if ($names) {
		$sql .= ' AND name NOT IN (' . implode(',', array_fill(0, count($names), '?')) . ')';
		$args = array_merge($args, $names);
	}
	$pdo->prepare($sql)->execute($args);
}

// ----------------------------------------------------------------------------- actions
// Each action_* function handles one ?action= value (see $routes at the end) and ends the
// request via reply()/fail() or by streaming raw bytes.

/**
 * 'ping' (no auth): health check used by server discovery. Creates/migrates the schema and
 * returns service info, poll interval and the peer server list.
 * @return void
 */
function action_ping(): void
{
	ensure_schema();
	reply([
		'service' => 'iot-broadcast',
		'api' => API_VERSION,
		'server' => SERVER_NAME,
		'time' => time(),
		'poll_interval' => POLL_INTERVAL,
		'peers' => peer_urls(),
	]);
}

/**
 * 'heartbeat' (device, POST JSON): registers or updates the device (state, IP, telemetry,
 * plugins, parameters, alarms, supported upgrade methods) and returns its tag, the poll
 * interval, whether a console session is open and the commands to execute.
 * A tag reported by the device is only used while the server has none (the manager's tag wins).
 * A heartbeat from an uninstalled device re-activates it.
 * @return void
 */
function action_heartbeat(): void
{
	require_key(DEVICE_KEY);
	require_method('POST');
	$b = json_body();
	$id = str_field($b, 'device_id', 64);
	if (!valid_device_id($id)) fail('invalid device_id');
	$now = time();
	$pdo = db();

	$stmt = $pdo->prepare("INSERT INTO devices
			(device_id, tag, ip, local_ip, platform, firmware, voltage, current, state, last_seen, last_server, created_at)
		VALUES (?, ?, ?, ?, ?, ?, ?, ?, 'active', ?, ?, ?)
		ON DUPLICATE KEY UPDATE
			tag = IF(tag = '', VALUES(tag), tag),
			ip = VALUES(ip), local_ip = VALUES(local_ip), platform = VALUES(platform),
			firmware = VALUES(firmware), voltage = VALUES(voltage), current = VALUES(current),
			state = 'active', last_seen = VALUES(last_seen), last_server = VALUES(last_server),
			fw_status = IF(fw_status IN ('uninstalled','uninstalling'), 'idle', fw_status)");
	$stmt->execute([
		$id, str_field($b, 'tag'), client_ip(), str_field($b, 'local_ip', 64), str_field($b, 'platform', 64),
		str_field($b, 'firmware', 64), (float)($b['voltage'] ?? 0), (float)($b['current'] ?? 0),
		$now, SERVER_NAME, $now,
	]);
	if (isset($b['plugins']) && is_array($b['plugins'])) sync_device_plugins($id, $b['plugins'], $now);
	// optional extras: current firmware parameters, alarm codes (UPPER_CASE, max 16) and upgrade methods (max 8)
	$params = clean_params($b['params'] ?? null);
	$alarms = [];
	foreach ((is_array($b['alarms'] ?? null) ? $b['alarms'] : []) as $a) {
		if (is_string($a) && preg_match('/^[A-Z0-9_]{1,32}$/', $a)) $alarms[] = $a;
	}
	$methods = [];
	foreach ((is_array($b['upgrade_methods'] ?? null) ? array_slice($b['upgrade_methods'], 0, 8) : []) as $m) {
		if (!is_array($m) || !valid_method((string)($m['id'] ?? ''))) continue;
		$methods[] = ['id' => $m['id'], 'name' => str_field($m, 'name', 128), 'executable' => !empty($m['executable'])];
	}
	$pdo->prepare('UPDATE devices SET fw_params=?, alarms=?, upgrade_methods=? WHERE device_id=?')->execute([
		$params ? json_encode($params) : null, json_encode(array_slice($alarms, 0, 16)),
		$methods ? json_encode($methods) : null, $id,
	]);

	// Deliver pending commands exactly once even when several servers share the database.
	// Each pending command is claimed with UPDATE ... WHERE status='pending'; only the request whose
	// UPDATE changed the row (rowCount() === 1) sends it. A concurrent heartbeat handled by another
	// server instance sees rowCount() 0 for the same command and skips it.
	$commands = [];   // commands returned to the device in this response
	$sel = $pdo->prepare("SELECT c.id, c.type, c.firmware_id, c.arg, c.params, f.name, f.version, f.size, f.crc32,
			p.name AS p_name, p.version AS p_version, p.platform AS p_platform, p.size AS p_size, p.crc32 AS p_crc32
		FROM commands c
		LEFT JOIN firmwares f ON c.type = 'upgrade' AND f.id = c.firmware_id
		LEFT JOIN plugins p ON c.type = 'install_plugin' AND p.id = c.firmware_id
		WHERE c.device_id = ? AND c.status = 'pending' ORDER BY c.id");
	$sel->execute([$id]);
	$claim = $pdo->prepare("UPDATE commands SET status='sent', updated_at=? WHERE id=? AND status='pending'");
	foreach ($sel->fetchAll() as $row) {
		$claim->execute([$now, $row['id']]);
		if ($claim->rowCount() !== 1) continue;
		$cmd = ['id' => (int)$row['id'], 'type' => $row['type']];
		if ($row['type'] === 'upgrade') {
			$cmd['firmware'] = [
				'id' => (int)$row['firmware_id'], 'name' => $row['name'], 'version' => $row['version'],
				'size' => (int)$row['size'], 'crc32' => (int)$row['crc32'],
			];
			if ($row['arg'] !== '') $cmd['method'] = $row['arg'];
			$p = $row['params'] !== null ? json_decode($row['params'], true) : null;
			if (is_array($p) && $p) $cmd['params'] = $p;
		} elseif ($row['type'] === 'install_plugin') {
			$cmd['plugin'] = [
				'id' => (int)$row['firmware_id'], 'name' => $row['p_name'], 'version' => $row['p_version'],
				'platform' => $row['p_platform'], 'size' => (int)$row['p_size'], 'crc32' => (int)$row['p_crc32'],
			];
		} elseif ($row['type'] === 'remove_plugin') {
			$cmd['plugin'] = ['name' => $row['arg']];
		}
		$commands[] = $cmd;
	}

	$tag = $pdo->prepare('SELECT tag, console_until FROM devices WHERE device_id=?');
	$tag->execute([$id]);
	$dev = $tag->fetch();
	reply([
		'server' => SERVER_NAME,
		'time' => $now,
		'tag' => (string)$dev['tag'],
		'poll_interval' => POLL_INTERVAL,
		'console' => (int)$dev['console_until'] > $now,
		'commands' => $commands,
	]);
}

/**
 * 'fw_chunk' (device, GET id/offset/length): streams a piece of a firmware image.
 * @return void
 */
function action_fw_chunk(): void
{
	require_key(DEVICE_KEY);
	send_chunk('firmware', 'firmwares');
}

/**
 * 'plugin_chunk' (device, GET id/offset/length): streams a piece of a plugin library.
 * @return void
 */
function action_plugin_chunk(): void
{
	require_key(DEVICE_KEY);
	send_chunk('plugin', 'plugins');
}

/**
 * Streams bytes [offset, offset+length) of a package as application/octet-stream (length is
 * capped at MAX_CHUNK). The X-Package-Size header carries the total size; an offset at or past
 * the end returns an empty body. Fails with 404 if the package does not exist and 410 if its
 * bytes were already purged.
 * @param string $kind  'firmware' or 'plugin' (package_chunks.kind)
 * @param string $table metadata table: 'firmwares' or 'plugins'
 * @return void never returns
 */
function send_chunk(string $kind, string $table): void
{
	$id = (int)($_GET['id'] ?? 0);
	$offset = max(0, (int)($_GET['offset'] ?? 0));
	$length = min(MAX_CHUNK, max(1, (int)($_GET['length'] ?? MAX_CHUNK)));
	$meta = db()->prepare("SELECT size, LENGTH(data) AS inline_size, purged_at FROM `$table` WHERE id=?");
	$meta->execute([$id]);
	$row = $meta->fetch();
	if (!$row) fail('package not found', 404);
	if ((int)$row['purged_at'] > 0) fail('package data was removed after distribution; upload it again', 410);
	$size = (int)$row['size'];
	if ((int)$row['inline_size'] > 0) {
		// package stored by an older version in a single row
		$stmt = db()->prepare("SELECT SUBSTRING(data, ?, ?) FROM `$table` WHERE id=?");
		$stmt->execute([$offset + 1, $length, $id]);
		$chunk = (string)$stmt->fetchColumn();
	} elseif ($offset >= $size) {
		$chunk = '';
	} else {
		// load only the stored pieces overlapping the requested range, then cut the range out
		$end = min($offset + $length, $size);   // exclusive end of the requested range
		$first = intdiv($offset, STORE_CHUNK);   // seq of the first/last overlapping piece
		$last = intdiv($end - 1, STORE_CHUNK);
		$stmt = db()->prepare('SELECT data FROM package_chunks WHERE kind=? AND package_id=? AND seq BETWEEN ? AND ? ORDER BY seq');
		$stmt->execute([$kind, $id, $first, $last]);
		$buf = implode('', $stmt->fetchAll(PDO::FETCH_COLUMN));
		$chunk = (string)substr($buf, $offset - $first * STORE_CHUNK, $end - $offset);
	}
	http_response_code(200);
	header('Content-Type: application/octet-stream');
	header('Content-Length: ' . strlen($chunk));
	header('X-Package-Size: ' . $size);
	echo $chunk;
	exit;
}

/**
 * 'progress' (device, POST JSON): reports the stage/percent of a firmware or plugin operation.
 * With 'plugin' set, the device_plugins row is updated (or deleted for stage 'removed');
 * otherwise the firmware status columns of the device are updated ('installed' also stores the
 * new firmware version, 'uninstalled' marks the device uninstalled and drops its plugins).
 * In both cases the related command is updated via finish_command.
 * @return void
 */
function action_progress(): void
{
	require_key(DEVICE_KEY);
	require_method('POST');
	$b = json_body();
	$id = str_field($b, 'device_id', 64);
	if (!valid_device_id($id)) fail('invalid device_id');
	$stage = str_field($b, 'stage', 32);
	$plugin = str_field($b, 'plugin', 64);
	// valid stages differ for plugin and firmware operations
	$allowed = $plugin !== ''
		? ['downloading', 'verifying', 'installing', 'running', 'failed', 'removing', 'removed']
		: ['downloading', 'verifying', 'installing', 'restarting', 'installed', 'failed', 'uninstalling', 'uninstalled'];
	if (!in_array($stage, $allowed, true)) fail('invalid stage');
	if ($plugin !== '' && !valid_plugin_name($plugin)) fail('invalid plugin name');
	$percent = max(0, min(100, (int)($b['percent'] ?? 0)));
	$message = str_field($b, 'message');
	$cmdId = (int)($b['command_id'] ?? 0);   // command being executed; 0 if the report is not tied to one
	$now = time();
	$pdo = db();

	// plugin operation (reply() ends the request, so the firmware part below is skipped)
	if ($plugin !== '') {
		if ($stage === 'removed') {
			$pdo->prepare('DELETE FROM device_plugins WHERE device_id=? AND name=?')->execute([$id, $plugin]);
		} else {
			$pdo->prepare("INSERT INTO device_plugins (device_id, name, version, status, progress, message, updated_at)
				VALUES (?, ?, ?, ?, ?, ?, ?)
				ON DUPLICATE KEY UPDATE version = IF(VALUES(version) = '', version, VALUES(version)), status = VALUES(status),
					progress = VALUES(progress), message = VALUES(message), updated_at = VALUES(updated_at)")
				->execute([$id, $plugin, str_field($b, 'version', 64), $stage, $percent, $message, $now]);
		}
		$pdo->prepare('UPDATE devices SET last_seen=?, ip=?, last_server=? WHERE device_id=?')
			->execute([$now, client_ip(), SERVER_NAME, $id]);
		finish_command($cmdId, $id, $stage, $percent, $message, $now);
		reply(['time' => $now]);
	}

	// firmware / uninstall operation
	$sql = "UPDATE devices SET fw_status=?, fw_progress=?, fw_message=?, last_seen=?, ip=?, last_server=?";
	$args = [$stage, $percent, $message, $now, client_ip(), SERVER_NAME];
	if ($stage === 'installed' && ($fw = str_field($b, 'firmware', 64)) !== '') {
		$sql .= ', firmware=?';
		$args[] = $fw;
	}
	if ($stage === 'uninstalled') $sql .= ", state='uninstalled'";
	$sql .= ' WHERE device_id=?';
	$args[] = $id;
	$pdo->prepare($sql)->execute($args);
	if ($stage === 'uninstalled') $pdo->prepare('DELETE FROM device_plugins WHERE device_id=?')->execute([$id]);

	finish_command($cmdId, $id, $stage, $percent, $message, $now);
	reply(['time' => $now]);
}

/**
 * Updates a command from a progress report: final stages (installed, uninstalled, running,
 * removed) mark it 'done', 'failed' marks it failed, anything else 'running'. Cancelled commands
 * are left alone, and the device id must match so devices cannot touch others' commands.
 * Once the device is past downloading, the package bytes are purged if no other device needs them.
 * @param int    $cmdId    commands.id (<= 0: nothing to do)
 * @param string $deviceId reporting device
 * @param string $stage    reported stage
 * @param int    $percent  0..100
 * @param string $message  status/error text
 * @param int    $now      current unix time
 * @return void
 */
function finish_command(int $cmdId, string $deviceId, string $stage, int $percent, string $message, int $now): void
{
	if ($cmdId <= 0) return;
	$status = in_array($stage, ['installed', 'uninstalled', 'running', 'removed'], true) ? 'done' : ($stage === 'failed' ? 'failed' : 'running');
	db()->prepare("UPDATE commands SET status=?, stage=?, progress=?, message=?, updated_at=? WHERE id=? AND device_id=? AND status<>'cancelled'")
		->execute([$status, $stage, $percent, $message, $now, $cmdId, $deviceId]);
	if ($stage === 'downloading') return;   // still needs the bytes
	$cmd = db()->prepare('SELECT type, firmware_id FROM commands WHERE id=?');
	$cmd->execute([$cmdId]);
	$c = $cmd->fetch();
	if ($c && $c['type'] === 'upgrade') purge_package('firmware', (int)$c['firmware_id']);
	if ($c && $c['type'] === 'install_plugin') purge_package('plugin', (int)$c['firmware_id']);
}

/**
 * 'devices' (manager, GET): returns all devices with their plugins, parameters, alarms and
 * upgrade methods. 'online' = active and contacted within OFFLINE_AFTER seconds.
 * Empty JSON objects are sent as {} (not []) so clients can always parse them as objects.
 * @return void
 */
function action_devices(): void
{
	require_key(MANAGER_KEY);
	$now = time();
	$rows = db()->query('SELECT * FROM devices ORDER BY device_id')->fetchAll();
	$plugins = [];   // device_id => list of plugin states
	foreach (db()->query('SELECT device_id, name, version, status, progress, message, telemetry FROM device_plugins ORDER BY name') as $p) {
		$telemetry = $p['telemetry'] !== null ? json_decode($p['telemetry'], true) : null;
		$plugins[$p['device_id']][] = [
			'name' => $p['name'], 'version' => $p['version'], 'status' => $p['status'],
			'progress' => (int)$p['progress'], 'message' => $p['message'],
			'telemetry' => is_array($telemetry) ? (object)$telemetry : new stdClass(),
		];
	}
	$out = [];
	foreach ($rows as $r) {
		$out[] = [
			'device_id' => $r['device_id'],
			'online' => $r['state'] === 'active' && ($now - (int)$r['last_seen']) <= OFFLINE_AFTER,
			'ip' => $r['ip'],
			'local_ip' => $r['local_ip'],
			'tag' => $r['tag'],
			'platform' => $r['platform'],
			'firmware' => $r['firmware'],
			'fw_status' => $r['fw_status'],
			'fw_progress' => (int)$r['fw_progress'],
			'fw_message' => $r['fw_message'],
			'voltage' => (float)$r['voltage'],
			'current' => (float)$r['current'],
			'state' => $r['state'],
			'last_seen' => (int)$r['last_seen'],
			'last_server' => $r['last_server'],
			'plugins' => $plugins[$r['device_id']] ?? [],
			'params' => (object)(json_decode((string)($r['fw_params'] ?? ''), true) ?: []),
			'alarms' => json_decode((string)($r['alarms'] ?? ''), true) ?: [],
			'upgrade_methods' => json_decode((string)($r['upgrade_methods'] ?? ''), true) ?: [],
		];
	}
	reply(['server' => SERVER_NAME, 'time' => $now, 'devices' => $out]);
}

/**
 * 'firmwares' (manager, GET): lists uploaded firmware metadata, newest first (purged_at > 0 = bytes removed).
 * @return void
 */
function action_firmwares(): void
{
	require_key(MANAGER_KEY);
	$rows = db()->query('SELECT id, name, version, size, crc32, created_at, purged_at FROM firmwares ORDER BY id DESC')->fetchAll();
	foreach ($rows as &$r) {
		foreach (['id', 'size', 'crc32', 'created_at', 'purged_at'] as $k) $r[$k] = (int)$r[$k];
	}
	reply(['firmwares' => $rows]);
}

/**
 * 'upload_firmware' (manager, POST raw bytes; query name, version): stores a firmware image
 * (metadata row + chunks in one transaction) and returns its id, size and CRC32.
 * Fails if the body is empty (often PHP's post_max_size) or larger than MAX_FIRMWARE.
 * Afterwards old packages nobody needs are purged.
 * @return void
 */
function action_upload_firmware(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$version = clip(trim((string)($_GET['version'] ?? '')), 64);
	$name = clip(basename(trim((string)($_GET['name'] ?? 'firmware.bin'))), 255);
	if ($version === '') fail('version required');
	$data = file_get_contents('php://input');
	$size = strlen($data);
	if ($size === 0) fail('empty firmware (check post_max_size / upload limits)');
	if ($size > MAX_FIRMWARE) fail('firmware too large', 413);
	$crc = crc32($data);
	$pdo = db();
	$pdo->beginTransaction();
	$pdo->prepare("INSERT INTO firmwares (name, version, size, crc32, data, created_at) VALUES (?, ?, ?, ?, '', ?)")
		->execute([$name, $version, $size, $crc, time()]);
	$fwId = (int)$pdo->lastInsertId();
	store_package_chunks('firmware', $fwId, $data);
	$pdo->commit();
	purge_stale_packages();
	reply(['firmware_id' => $fwId, 'size' => $size, 'crc32' => $crc, 'version' => $version]);
}

/**
 * 'upgrade' (manager, POST JSON {device_ids, firmware_id, method?, params?}): queues an upgrade
 * command for each active device in the list. Returns the ids actually queued.
 * @return void
 */
function action_upgrade(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$b = json_body();
	$fwId = (int)($b['firmware_id'] ?? 0);
	$chk = db()->prepare('SELECT id FROM firmwares WHERE id=?');
	$chk->execute([$fwId]);
	if (!$chk->fetchColumn()) fail('firmware not found', 404);
	$params = null;
	if (isset($b['params'])) {
		$params = clean_params($b['params']);
		if ($params === null) fail('invalid params (object of up to 16 entries: lower-case key => number or short text)');
	}
	$method = (string)($b['method'] ?? '');
	if ($method !== '' && !valid_method($method)) fail('invalid method');
	$queued = queue_command(device_ids($b), 'upgrade', $fwId, 'pending', $params, $method);
	reply(['queued' => $queued]);
}

// Firmware parameters: {key: number|string}, keys [a-z0-9_] up to 32 chars, max 16 entries.
/**
 * Validates a firmware parameter object (keys must start with a letter, strings max 64 bytes).
 * @param mixed $p decoded JSON value
 * @return array|null the parameters, or null if anything is invalid (all-or-nothing)
 */
function clean_params($p): ?array
{
	if (!is_array($p) || count($p) > 16) return null;
	$out = [];
	foreach ($p as $k => $v) {
		if (!is_string($k) || !preg_match('/^[a-z][a-z0-9_]{0,31}$/', $k)) return null;
		if (is_int($v) || is_float($v)) $out[$k] = $v;
		elseif (is_string($v) && strlen($v) <= 64) $out[$k] = $v;
		else return null;
	}
	return $out;
}

/**
 * 'uninstall' (manager, POST JSON {device_ids}): queues an uninstall command for each active
 * device and sets its firmware status to 'uninstalling'.
 * @return void
 */
function action_uninstall(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$queued = queue_command(device_ids(json_body()), 'uninstall', null, 'uninstalling');
	reply(['queued' => $queued]);
}

/**
 * Upgrade method id rule: lower-case letter followed by up to 31 lower-case letters, digits or '-'.
 * @param string $m
 * @return bool
 */
function valid_method(string $m): bool
{
	return (bool)preg_match('/^[a-z][a-z0-9-]{0,31}$/', $m);
}

/**
 * Queues a firmware-level command (upgrade/uninstall) for each listed device that exists and is
 * active. Per device, in one transaction: cancels its open commands (only upgrades when queuing an
 * upgrade, otherwise all), inserts the pending command and sets fw_status to $deviceStatus.
 * @param string[]   $ids          target device ids
 * @param string     $type         'upgrade' or 'uninstall'
 * @param int|null   $fwId         firmware id for upgrades
 * @param string     $deviceStatus fw_status shown until the device reports progress
 * @param array|null $params       firmware parameters (stored as JSON)
 * @param string     $method       upgrade method id ('' = device default), stored in commands.arg
 * @return string[] ids of the devices the command was queued for
 */
function queue_command(array $ids, string $type, ?int $fwId, string $deviceStatus, ?array $params = null, string $method = ''): array
{
	$pdo = db();
	$now = time();
	$exists = $pdo->prepare("SELECT 1 FROM devices WHERE device_id=? AND state='active'");
	$ins = $pdo->prepare("INSERT INTO commands (device_id, type, firmware_id, params, arg, status, created_at, updated_at) VALUES (?, ?, ?, ?, ?, 'pending', ?, ?)");
	$paramsJson = $params ? json_encode($params) : null;
	$upd = $pdo->prepare("UPDATE devices SET fw_status=?, fw_progress=0, fw_message=? WHERE device_id=?");
	$queued = [];
	foreach ($ids as $id) {
		$exists->execute([$id]);
		if (!$exists->fetchColumn()) continue;
		$pdo->beginTransaction();
		cancel_open_commands($id, $type === 'upgrade' ? ['upgrade'] : null);
		$ins->execute([$id, $type, $fwId, $paramsJson, $method, $now, $now]);
		$upd->execute([$deviceStatus, 'queued ' . $type, $id]);
		$pdo->commit();
		$queued[] = $id;
	}
	return $queued;
}

/**
 * 'plugins' (manager, GET): lists uploaded plugin metadata, newest first (purged_at > 0 = bytes removed).
 * @return void
 */
function action_plugins(): void
{
	require_key(MANAGER_KEY);
	$rows = db()->query('SELECT id, name, version, platform, size, crc32, created_at, purged_at FROM plugins ORDER BY id DESC')->fetchAll();
	foreach ($rows as &$r) {
		foreach (['id', 'size', 'crc32', 'created_at', 'purged_at'] as $k) $r[$k] = (int)$r[$k];
	}
	reply(['plugins' => $rows]);
}

/**
 * 'upload_plugin' (manager, POST raw bytes; query name, version, platform): validates and stores
 * a plugin library like upload_firmware and returns its id, size and CRC32.
 * @return void
 */
function action_upload_plugin(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$name = trim((string)($_GET['name'] ?? ''));
	$version = clip(trim((string)($_GET['version'] ?? '')), 64);
	$platform = trim((string)($_GET['platform'] ?? ''));
	if (!valid_plugin_name($name)) fail('invalid plugin name (letters, digits, _ . - ; max 64)');
	if ($version === '') fail('version required');
	if (!valid_platform($platform)) fail('invalid platform (e.g. windows-x64, linux-arm64, macos-universal, any)');
	$data = file_get_contents('php://input');
	$size = strlen($data);
	if ($size === 0) fail('empty plugin (check post_max_size / upload limits)');
	if ($size > MAX_FIRMWARE) fail('plugin too large', 413);
	$crc = crc32($data);
	$pdo = db();
	$pdo->beginTransaction();
	$pdo->prepare("INSERT INTO plugins (name, version, platform, size, crc32, data, created_at) VALUES (?, ?, ?, ?, ?, '', ?)")
		->execute([$name, $version, $platform, $size, $crc, time()]);
	$pluginId = (int)$pdo->lastInsertId();
	store_package_chunks('plugin', $pluginId, $data);
	$pdo->commit();
	purge_stale_packages();
	reply(['plugin_id' => $pluginId, 'size' => $size, 'crc32' => $crc, 'name' => $name, 'version' => $version]);
}

/**
 * 'install_plugin' (manager, POST JSON {device_ids, plugin_id}): queues installation of an
 * uploaded plugin on the listed devices. Fails with 404 for an unknown plugin id.
 * @return void
 */
function action_install_plugin(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$b = json_body();
	$pluginId = (int)($b['plugin_id'] ?? 0);
	$chk = db()->prepare('SELECT name, version FROM plugins WHERE id=?');
	$chk->execute([$pluginId]);
	$p = $chk->fetch();
	if (!$p) fail('plugin not found', 404);
	reply(['queued' => queue_plugin_command(device_ids($b), 'install_plugin', $pluginId, $p['name'], $p['version'])]);
}

/**
 * 'remove_plugin' (manager, POST JSON {device_ids, name}): queues removal of a plugin by name.
 * @return void
 */
function action_remove_plugin(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$b = json_body();
	$name = str_field($b, 'name', 64);
	if (!valid_plugin_name($name)) fail('invalid plugin name');
	reply(['queued' => queue_plugin_command(device_ids($b), 'remove_plugin', null, $name, '')]);
}

/**
 * Queues a plugin command for each listed device that exists and is active. Per device, in one
 * transaction: cancels open install/remove commands for the same plugin name, inserts the
 * pending command (plugin name in commands.arg, plugin id in firmware_id) and creates/updates
 * the device_plugins row with status 'pending' (install) or 'removing' so the manager sees it at once.
 * @param string[] $ids      target device ids
 * @param string   $type     'install_plugin' or 'remove_plugin'
 * @param int|null $pluginId plugins.id for installs, null for removals
 * @param string   $name     plugin name
 * @param string   $version  plugin version ('' keeps the stored version)
 * @return string[] ids of the devices the command was queued for
 */
function queue_plugin_command(array $ids, string $type, ?int $pluginId, string $name, string $version): array
{
	$pdo = db();
	$now = time();
	$exists = $pdo->prepare("SELECT 1 FROM devices WHERE device_id=? AND state='active'");
	$ins = $pdo->prepare("INSERT INTO commands (device_id, type, firmware_id, arg, status, created_at, updated_at) VALUES (?, ?, ?, ?, 'pending', ?, ?)");
	$row = $pdo->prepare("INSERT INTO device_plugins (device_id, name, version, status, progress, message, updated_at)
		VALUES (?, ?, ?, ?, 0, ?, ?)
		ON DUPLICATE KEY UPDATE version = IF(VALUES(version) = '', version, VALUES(version)), status = VALUES(status),
			progress = 0, message = VALUES(message), updated_at = VALUES(updated_at)");
	$status = $type === 'install_plugin' ? 'pending' : 'removing';
	$queued = [];
	foreach ($ids as $id) {
		$exists->execute([$id]);
		if (!$exists->fetchColumn()) continue;
		$pdo->beginTransaction();
		cancel_open_commands($id, ['install_plugin', 'remove_plugin'], $name);
		$ins->execute([$id, $type, $pluginId, $name, $now, $now]);
		$row->execute([$id, $name, $version, $status, 'queued ' . str_replace('_', ' ', $type), $now]);
		$pdo->commit();
		$queued[] = $id;
	}
	return $queued;
}

// ----------------------------------------------------------------------------- simulated console
const CONSOLE_SESSION = 60;   // seconds a console stays open after the manager's last read/send

// The console is a relay through the database: the manager writes commands to console_in and
// reads console_out; the device polls console_sync to push its output and fetch commands.
// The device only syncs while devices.console_until lies in the future (flag 'console' in heartbeats).

/**
 * Reads and validates 'device_id' from the given source; fails with 400 if invalid.
 * @param array $src $_GET or decoded JSON body
 * @return string
 */
function console_device_id(array $src): string
{
	$id = str_field($src, 'device_id', 64);
	if (!valid_device_id($id)) fail('invalid device_id');
	return $id;
}

/**
 * Keeps the console session of a device open for another CONSOLE_SESSION seconds.
 * @param string $id device id
 * @return void
 */
function console_touch(string $id): void
{
	db()->prepare('UPDATE devices SET console_until=? WHERE device_id=?')->execute([time() + CONSOLE_SESSION, $id]);
}

/**
 * 'console_open' (manager, GET device_id): opens/extends the console session, deletes console
 * rows older than one hour (all devices) and returns the newest output id, so the manager only
 * reads lines produced after opening.
 * @return void
 */
function action_console_open(): void
{
	require_key(MANAGER_KEY);
	$id = console_device_id($_GET);
	$pdo = db();
	$pdo->prepare('DELETE FROM console_out WHERE created_at < ?')->execute([time() - 3600]);
	$pdo->prepare('DELETE FROM console_in WHERE created_at < ?')->execute([time() - 3600]);
	console_touch($id);
	$last = $pdo->prepare('SELECT COALESCE(MAX(id), 0) FROM console_out WHERE device_id=?');
	$last->execute([$id]);
	reply(['last_id' => (int)$last->fetchColumn()]);
}

/**
 * 'console_read' (manager, GET device_id, after): returns up to 500 output lines with id > after
 * and whether the device is online; also extends the session.
 * @return void
 */
function action_console_read(): void
{
	require_key(MANAGER_KEY);
	$id = console_device_id($_GET);
	$after = max(0, (int)($_GET['after'] ?? 0));
	console_touch($id);
	$stmt = db()->prepare('SELECT id, text FROM console_out WHERE device_id=? AND id>? ORDER BY id LIMIT 500');
	$stmt->execute([$id, $after]);
	$lines = array_map(fn($r) => ['id' => (int)$r['id'], 'text' => $r['text']], $stmt->fetchAll());
	$dev = db()->prepare('SELECT state, last_seen FROM devices WHERE device_id=?');
	$dev->execute([$id]);
	$d = $dev->fetch();
	$online = $d && $d['state'] === 'active' && (time() - (int)$d['last_seen']) <= OFFLINE_AFTER;
	reply(['lines' => $lines, 'online' => $online]);
}

/**
 * 'console_send' (manager, POST JSON {device_id, command}): queues a console command for the device.
 * @return void
 */
function action_console_send(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$b = json_body();
	$id = console_device_id($b);
	$command = str_field($b, 'command', 255);
	if ($command === '') fail('command required');
	console_touch($id);
	db()->prepare('INSERT INTO console_in (device_id, command, created_at) VALUES (?, ?, ?)')->execute([$id, $command, time()]);
	reply(['queued' => true]);
}

// Device pushes new console lines and receives pending console commands (waits up to 2 s for one).
function action_console_sync(): void
{
	require_key(DEVICE_KEY);
	require_method('POST');
	$b = json_body();
	$id = console_device_id($b);
	$pdo = db();
	$now = time();
	$lines = isset($b['lines']) && is_array($b['lines']) ? array_slice($b['lines'], 0, 500) : [];
	if ($lines) {
		$ins = $pdo->prepare('INSERT INTO console_out (device_id, text, created_at) VALUES (?, ?, ?)');
		foreach ($lines as $line) {
			if (is_scalar($line)) $ins->execute([$id, clip((string)$line, 2000), $now]);
		}
	}
	$pdo->prepare('UPDATE devices SET last_seen=? WHERE device_id=?')->execute([$now, $id]);

	// Short long-poll: if the device sent no lines, wait up to 2 s (checking every 250 ms) for a
	// command, so typed commands reach the device quickly without it polling constantly. If it did
	// send lines, answer at once. Commands are claimed like heartbeat commands (UPDATE ... taken=0 +
	// rowCount), so each is delivered exactly once even with several servers.
	$sel = $pdo->prepare('SELECT id, command FROM console_in WHERE device_id=? AND taken=0 ORDER BY id LIMIT 20');
	$take = $pdo->prepare('UPDATE console_in SET taken=1 WHERE id=? AND taken=0');
	$state = $pdo->prepare('SELECT console_until FROM devices WHERE device_id=?');
	$deadline = microtime(true) + ($lines ? 0 : 2.0);
	do {
		$commands = [];
		$sel->execute([$id]);
		foreach ($sel->fetchAll() as $row) {
			$take->execute([$row['id']]);
			if ($take->rowCount() === 1) $commands[] = $row['command'];
		}
		if ($commands || microtime(true) >= $deadline) break;
		usleep(250000);
	} while (true);
	// 'active' = false tells the device the manager closed the console (session expired)
	$state->execute([$id]);
	reply(['active' => (int)$state->fetchColumn() > time(), 'commands' => $commands]);
}

/**
 * 'set_tag' (manager, POST JSON {device_id, tag}): sets the device tag; returns rows updated.
 * The device receives the new tag in its next heartbeat response.
 * @return void
 */
function action_set_tag(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$b = json_body();
	$id = str_field($b, 'device_id', 64);
	if (!valid_device_id($id)) fail('invalid device_id');
	$stmt = db()->prepare('UPDATE devices SET tag=? WHERE device_id=?');
	$stmt->execute([str_field($b, 'tag'), $id]);
	reply(['updated' => $stmt->rowCount()]);
}

/**
 * 'delete_device' (manager, POST JSON {device_id}): deletes the device and all its commands,
 * plugin rows and console data. A running device re-registers on its next heartbeat.
 * @return void
 */
function action_delete_device(): void
{
	require_key(MANAGER_KEY);
	require_method('POST');
	$b = json_body();
	$id = str_field($b, 'device_id', 64);
	if (!valid_device_id($id)) fail('invalid device_id');
	db()->prepare('DELETE FROM commands WHERE device_id=?')->execute([$id]);
	db()->prepare('DELETE FROM device_plugins WHERE device_id=?')->execute([$id]);
	db()->prepare('DELETE FROM console_out WHERE device_id=?')->execute([$id]);
	db()->prepare('DELETE FROM console_in WHERE device_id=?')->execute([$id]);
	$stmt = db()->prepare('DELETE FROM devices WHERE device_id=?');
	$stmt->execute([$id]);
	reply(['deleted' => $stmt->rowCount()]);
}

// ----------------------------------------------------------------------------- router
// Maps ?action=<name> to its handler. A request without action defaults to 'ping'.
$routes = [
	'ping' => 'action_ping',
	'heartbeat' => 'action_heartbeat',
	'fw_chunk' => 'action_fw_chunk',
	'plugin_chunk' => 'action_plugin_chunk',
	'progress' => 'action_progress',
	'devices' => 'action_devices',
	'firmwares' => 'action_firmwares',
	'upload_firmware' => 'action_upload_firmware',
	'upgrade' => 'action_upgrade',
	'uninstall' => 'action_uninstall',
	'plugins' => 'action_plugins',
	'upload_plugin' => 'action_upload_plugin',
	'install_plugin' => 'action_install_plugin',
	'remove_plugin' => 'action_remove_plugin',
	'console_open' => 'action_console_open',
	'console_read' => 'action_console_read',
	'console_send' => 'action_console_send',
	'console_sync' => 'action_console_sync',
	'set_tag' => 'action_set_tag',
	'delete_device' => 'action_delete_device',
];

// requested action; unknown names get HTTP 404
$action = (string)($_GET['action'] ?? 'ping');
if (!isset($routes[$action])) fail('unknown action', 404);
$routes[$action]();
