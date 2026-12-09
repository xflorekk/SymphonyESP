import socket
import threading

from pathlib import Path
from urllib.parse import urlparse

from PySide6.QtCore import Qt, Signal, QTimer

from PySide6.QtWidgets import (
    QMainWindow,
    QWidget,
    QVBoxLayout,
    QHBoxLayout,
    QFormLayout,
    QGroupBox,
    QPushButton,
    QListWidget,
    QLabel,
    QSlider,
    QPlainTextEdit,
    QSpinBox,
    QLineEdit,
    QComboBox,
    QRadioButton,
    QButtonGroup,
    QFileDialog,
    QProgressBar
)

from ..models.device import Device
from ..models.enums import Codec, AppState

from ..network.ssdp_client import SSDPClient
from ..network.tcp_client import TCPClient

from ..protocol.command import Command
from ..protocol.response import Response, ResponseType

from ..audio.audio_server import AudioServer


class MainWindow(QMainWindow):

    devices_found = Signal(object)
    response_received = Signal(object, object)
    log_received = Signal(str)
    connection_lost = Signal(object)

    def __init__(self):

        super().__init__()

        self.devices: list[Device] = []

        self.tcp_client: TCPClient | None = None
        self.audio_server: AudioServer | None = None

        self.selected_audio_file: str | None = None

        self.setWindowTitle("SymphonyApp")
        self.resize(950, 900)

        self.devices_found.connect(
            self.show_devices
        )

        self.response_received.connect(
            self.handle_response
        )

        self.log_received.connect(
            self.log
        )

        self.connection_lost.connect(
            self.handle_disconnect
        )

        self.setup_ui()

        # Refresh audio statistics every 500 ms.

        self.stats_timer = QTimer(self)

        self.stats_timer.timeout.connect(
            self.update_audio_statistics
        )

        self.stats_timer.start(500)

    # ==================================================
    # User interface
    # ==================================================

    def setup_ui(self) -> None:

        central_widget = QWidget()

        self.setCentralWidget(central_widget)

        layout = QVBoxLayout(central_widget)

        title = QLabel("SymphonyApp")

        title.setStyleSheet(
            "font-size: 24px; font-weight: bold;"
        )

        layout.addWidget(title)

        self.setup_connection_ui(layout)
        self.setup_status_ui(layout)
        self.setup_playback_ui(layout)
        self.setup_audio_source_ui(layout)
        self.setup_statistics_ui(layout)
        self.setup_log_ui(layout)

        self.update_connection_mode()
        self.update_connection_controls(False)

    # ==================================================
    # Connection UI
    # ==================================================

    def setup_connection_ui(self, layout) -> None:

        group = QGroupBox("Device connection")

        group_layout = QVBoxLayout(group)

        mode_layout = QHBoxLayout()

        self.ssdp_radio = QRadioButton(
            "SSDP Discovery"
        )

        self.manual_radio = QRadioButton(
            "Manual IP"
        )

        self.connection_mode = QButtonGroup(self)

        self.connection_mode.addButton(
            self.ssdp_radio
        )

        self.connection_mode.addButton(
            self.manual_radio
        )

        self.manual_radio.setChecked(True)

        mode_layout.addWidget(self.ssdp_radio)
        mode_layout.addWidget(self.manual_radio)

        group_layout.addLayout(mode_layout)

        # Control port

        port_layout = QHBoxLayout()

        self.control_port = QSpinBox()
        self.control_port.setRange(1, 65535)
        self.control_port.setValue(9001)

        port_layout.addWidget(
            QLabel("TCP control port:")
        )

        port_layout.addWidget(
            self.control_port
        )

        group_layout.addLayout(port_layout)

        # Manual connection

        self.manual_widget = QWidget()

        manual_layout = QHBoxLayout(
            self.manual_widget
        )

        self.ip_address_input = QLineEdit()

        self.ip_address_input.setPlaceholderText(
            "192.168.0.45"
        )

        manual_layout.addWidget(
            QLabel("ESP32 IP address:")
        )

        manual_layout.addWidget(
            self.ip_address_input
        )

        group_layout.addWidget(
            self.manual_widget
        )

        # SSDP discovery

        self.discovery_widget = QWidget()

        discovery_layout = QVBoxLayout(
            self.discovery_widget
        )

        self.discover_button = QPushButton(
            "Discover devices"
        )

        self.discover_button.clicked.connect(
            self.discover_devices
        )

        self.device_list = QListWidget()
        self.device_list.setMaximumHeight(100)

        discovery_layout.addWidget(
            self.discover_button
        )

        discovery_layout.addWidget(
            self.device_list
        )

        group_layout.addWidget(
            self.discovery_widget
        )

        self.ssdp_radio.toggled.connect(
            self.update_connection_mode
        )

        # Connect / Disconnect

        connection_layout = QHBoxLayout()

        self.connect_button = QPushButton(
            "Connect"
        )

        self.disconnect_button = QPushButton(
            "Disconnect"
        )

        self.connect_button.clicked.connect(
            self.connect_device
        )

        self.disconnect_button.clicked.connect(
            self.disconnect_device
        )

        connection_layout.addWidget(
            self.connect_button
        )

        connection_layout.addWidget(
            self.disconnect_button
        )

        group_layout.addLayout(
            connection_layout
        )

        self.connection_label = QLabel(
            "Connection: Disconnected"
        )

        group_layout.addWidget(
            self.connection_label
        )

        layout.addWidget(group)

    # ==================================================
    # Device status UI
    # ==================================================

    def setup_status_ui(self, layout) -> None:

        group = QGroupBox("Device status")

        form = QFormLayout(group)

        self.state_label = QLabel("Unknown")
        self.source_label = QLabel("Unknown")
        self.format_label = QLabel("Unknown")
        self.uptime_label = QLabel("Unknown")

        for label in (
            self.state_label,
            self.source_label,
            self.format_label,
            self.uptime_label
        ):
            label.setTextFormat(
                Qt.TextFormat.PlainText
            )

        form.addRow("State:", self.state_label)
        form.addRow("Source:", self.source_label)
        form.addRow("Audio format:", self.format_label)
        form.addRow("Uptime:", self.uptime_label)

        status_layout = QHBoxLayout()

        self.status_button = QPushButton(
            "Get status"
        )

        self.diag_button = QPushButton(
            "Get diagnostics"
        )

        self.status_button.clicked.connect(
            lambda: self.send_simple_command(
                Command.get_status
            )
        )

        self.diag_button.clicked.connect(
            lambda: self.send_simple_command(
                Command.get_diag
            )
        )

        status_layout.addWidget(self.status_button)
        status_layout.addWidget(self.diag_button)

        form.addRow(status_layout)

        layout.addWidget(group)

    # ==================================================
    # Playback UI
    # ==================================================

    def setup_playback_ui(self, layout) -> None:

        group = QGroupBox("Playback controls")

        group_layout = QVBoxLayout(group)

        playback_layout = QHBoxLayout()

        self.play_button = QPushButton("Play")
        self.pause_button = QPushButton("Pause")
        self.stop_button = QPushButton("Stop")
        self.resume_button = QPushButton("Resume")

        self.play_button.clicked.connect(
            lambda: self.send_simple_command(
                Command.play
            )
        )

        self.pause_button.clicked.connect(
            lambda: self.send_simple_command(
                Command.pause
            )
        )

        self.stop_button.clicked.connect(
            self.stop_playback
        )

        self.resume_button.clicked.connect(
            lambda: self.send_simple_command(
                Command.resume
            )
        )

        for button in (
            self.play_button,
            self.pause_button,
            self.stop_button,
            self.resume_button
        ):

            playback_layout.addWidget(button)

        group_layout.addLayout(playback_layout)

        # Volume

        volume_layout = QHBoxLayout()

        self.volume_label = QLabel(
            "Volume: Unknown"
        )

        self.volume_slider = QSlider(
            Qt.Orientation.Horizontal
        )

        self.volume_slider.setRange(0, 100)
        self.volume_slider.setValue(20)

        self.volume_slider.valueChanged.connect(
            lambda value: self.volume_label.setText(
                f"Volume: {value}"
            )
        )

        self.volume_slider.sliderReleased.connect(
            self.set_volume
        )

        volume_layout.addWidget(
            self.volume_label
        )

        volume_layout.addWidget(
            self.volume_slider
        )

        group_layout.addLayout(volume_layout)

        layout.addWidget(group)

    # ==================================================
    # Audio source UI
    # ==================================================

    def setup_audio_source_ui(self, layout) -> None:

        group = QGroupBox("Audio source")

        group_layout = QVBoxLayout(group)

        # Source selection

        source_layout = QHBoxLayout()

        self.source_combo = QComboBox()

        self.source_combo.addItem(
            "Local audio file", "local"
        )

        self.source_combo.addItem(
            "External TCP stream", "tcp"
        )

        self.source_combo.addItem(
            "Internet radio", "radio"
        )

        self.source_combo.addItem(
            "I2S input", "i2s"
        )

        source_layout.addWidget(
            QLabel("Source:")
        )

        source_layout.addWidget(
            self.source_combo
        )

        self.codec_combo = QComboBox()

        for codec in (
            Codec.MP3,
            Codec.AAC,
            Codec.PCM,
            Codec.NONE
        ):

            self.codec_combo.addItem(
                codec.name,
                int(codec)
            )

        source_layout.addWidget(
            QLabel("Codec:")
        )

        source_layout.addWidget(
            self.codec_combo
        )

        group_layout.addLayout(source_layout)

        # Local audio file

        self.local_file_widget = QWidget()

        local_layout = QVBoxLayout(
            self.local_file_widget
        )

        file_layout = QHBoxLayout()

        self.audio_file_input = QLineEdit()

        self.audio_file_input.setReadOnly(True)

        self.audio_file_input.setPlaceholderText(
            "Select an audio file..."
        )

        self.browse_button = QPushButton(
            "Browse..."
        )

        self.browse_button.clicked.connect(
            self.select_audio_file
        )

        file_layout.addWidget(
            self.audio_file_input
        )

        file_layout.addWidget(
            self.browse_button
        )

        local_layout.addLayout(file_layout)

        self.file_size_label = QLabel(
            "File size: Unknown"
        )

        self.server_ip_label = QLabel(
            "Server IP: Automatic"
        )

        local_layout.addWidget(
            self.file_size_label
        )

        local_layout.addWidget(
            self.server_ip_label
        )

        audio_port_layout = QHBoxLayout()

        self.audio_server_port = QSpinBox()

        self.audio_server_port.setRange(1, 65535)
        self.audio_server_port.setValue(8000)

        audio_port_layout.addWidget(
            QLabel("Audio server port:")
        )

        audio_port_layout.addWidget(
            self.audio_server_port
        )

        local_layout.addLayout(
            audio_port_layout
        )

        self.local_play_button = QPushButton(
            "Play local file"
        )

        self.local_play_button.clicked.connect(
            self.play_local_file
        )

        local_layout.addWidget(
            self.local_play_button
        )

        group_layout.addWidget(
            self.local_file_widget
        )

        # External TCP server

        self.tcp_stream_widget = QWidget()

        tcp_layout = QHBoxLayout(
            self.tcp_stream_widget
        )

        self.stream_host = QLineEdit()

        self.stream_host.setPlaceholderText(
            "External audio server IP"
        )

        self.stream_port = QSpinBox()

        self.stream_port.setRange(1, 65535)
        self.stream_port.setValue(8000)

        self.stream_button = QPushButton(
            "Play TCP stream"
        )

        self.stream_button.clicked.connect(
            self.play_tcp_stream
        )

        tcp_layout.addWidget(self.stream_host)
        tcp_layout.addWidget(self.stream_port)
        tcp_layout.addWidget(self.stream_button)

        group_layout.addWidget(
            self.tcp_stream_widget
        )

        # Internet radio

        self.radio_widget = QWidget()

        radio_layout = QHBoxLayout(
            self.radio_widget
        )

        self.radio_url = QLineEdit()

        self.radio_url.setPlaceholderText(
            "http://example.com/stream"
        )

        self.radio_button = QPushButton(
            "Play radio"
        )

        self.radio_button.clicked.connect(
            self.play_net_radio
        )

        radio_layout.addWidget(
            self.radio_url
        )

        radio_layout.addWidget(
            self.radio_button
        )

        group_layout.addWidget(
            self.radio_widget
        )

        # I2S source

        self.i2s_widget = QWidget()

        i2s_layout = QHBoxLayout(
            self.i2s_widget
        )

        self.i2s_button = QPushButton(
            "Play I2S input"
        )

        self.i2s_button.clicked.connect(
            self.play_i2s
        )

        i2s_layout.addWidget(
            self.i2s_button
        )

        group_layout.addWidget(
            self.i2s_widget
        )

        self.source_combo.currentIndexChanged.connect(
            self.update_source_ui
        )

        self.update_source_ui()

        layout.addWidget(group)

    # ==================================================
    # Audio server statistics UI
    # ==================================================

    def setup_statistics_ui(self, layout) -> None:

        group = QGroupBox(
            "Audio server statistics"
        )

        form = QFormLayout(group)

        self.audio_server_state = QLabel(
            "Stopped"
        )

        self.audio_client_state = QLabel(
            "Disconnected"
        )

        self.transferred_label = QLabel("0 B")
        self.chunks_label = QLabel("0 / 0")
        self.offset_label = QLabel("0 B")
        self.chunk_size_label = QLabel("0 B")
        self.errors_label = QLabel("0")

        self.audio_progress = QProgressBar()

        self.audio_progress.setRange(0, 100)
        self.audio_progress.setValue(0)

        form.addRow(
            "Server:",
            self.audio_server_state
        )

        form.addRow(
            "Audio client:",
            self.audio_client_state
        )

        form.addRow(
            "Transferred:",
            self.transferred_label
        )

        form.addRow(
            "Chunks completed / requested:",
            self.chunks_label
        )

        form.addRow(
            "Current offset:",
            self.offset_label
        )

        form.addRow(
            "Last chunk size:",
            self.chunk_size_label
        )

        form.addRow(
            "Errors:",
            self.errors_label
        )

        form.addRow(
            "Transfer position:",
            self.audio_progress
        )

        self.stop_server_button = QPushButton(
            "Stop audio server"
        )

        self.stop_server_button.clicked.connect(
            self.stop_audio_server
        )

        form.addRow(
            self.stop_server_button
        )

        layout.addWidget(group)

    # ==================================================
    # Logging UI
    # ==================================================

    def setup_log_ui(self, layout) -> None:

        group = QGroupBox("Communication log")

        group_layout = QVBoxLayout(group)

        self.log_output = QPlainTextEdit()

        self.log_output.setReadOnly(True)

        self.log_output.setMaximumBlockCount(
            2000
        )

        self.clear_log_button = QPushButton(
            "Clear log"
        )

        self.clear_log_button.clicked.connect(
            self.log_output.clear
        )

        group_layout.addWidget(
            self.log_output
        )

        group_layout.addWidget(
            self.clear_log_button
        )

        layout.addWidget(group, 1)

    # ==================================================
    # UI state
    # ==================================================

    def update_connection_mode(self) -> None:

        use_ssdp = self.ssdp_radio.isChecked()

        self.discovery_widget.setVisible(
            use_ssdp
        )

        self.manual_widget.setVisible(
            not use_ssdp
        )

    def update_source_ui(self) -> None:

        source = self.source_combo.currentData()

        self.local_file_widget.setVisible(
            source == "local"
        )

        self.tcp_stream_widget.setVisible(
            source == "tcp"
        )

        self.radio_widget.setVisible(
            source == "radio"
        )

        self.i2s_widget.setVisible(
            source == "i2s"
        )

    def update_connection_controls(
        self,
        connected: bool
    ) -> None:

        self.connect_button.setEnabled(
            not connected
        )

        self.disconnect_button.setEnabled(
            connected
        )

        connection_controls = [
            self.ssdp_radio,
            self.manual_radio,
            self.control_port,
            self.ip_address_input,
            self.device_list,
            self.discover_button
        ]

        for control in connection_controls:

            control.setEnabled(
                not connected
            )

        playback_controls = [
            self.play_button,
            self.pause_button,
            self.stop_button,
            self.resume_button,
            self.volume_slider,
            self.source_combo,
            self.codec_combo,
            self.browse_button,
            self.audio_server_port,
            self.local_play_button,
            self.stream_host,
            self.stream_port,
            self.stream_button,
            self.radio_url,
            self.radio_button,
            self.i2s_button,
            self.status_button,
            self.diag_button
        ]

        for control in playback_controls:

            control.setEnabled(connected)

        self.stop_server_button.setEnabled(
            self.audio_server is not None
        )

        # Commands not implemented in the current ESP32 firmware.
        for button in (
            self.play_button,
            self.i2s_button,
            self.diag_button
        ):
            button.setEnabled(False)
            button.setToolTip(
                "Not implemented in ESP32 firmware"
            )

        self.pause_button.setToolTip(
            "Pause active playback"
        )
        self.resume_button.setToolTip(
            "Resume paused playback"
        )
        self.local_play_button.setToolTip(
            "Start the audio server and request playback on ESP32"
        )

    # ==================================================
    # SSDP discovery
    # ==================================================

    def discover_devices(self) -> None:

        self.discover_button.setEnabled(False)
        self.connect_button.setEnabled(False)
        self.ssdp_radio.setEnabled(False)
        self.manual_radio.setEnabled(False)
        self.control_port.setEnabled(False)

        self.device_list.clear()
        self.devices.clear()

        self.log("Searching for devices...")

        port = self.control_port.value()

        threading.Thread(
            target=self._discovery_worker,
            args=(port,),
            daemon=True
        ).start()

    def _discovery_worker(
        self,
        port: int
    ) -> None:

        try:

            client = SSDPClient(
                control_port=port
            )

            devices = client.discover()

            self.devices_found.emit(devices)

        except Exception as error:

            self.log_received.emit(
                f"Discovery error: {error}"
            )

            self.devices_found.emit([])

    def show_devices(
        self,
        devices: list[Device]
    ) -> None:

        self.devices = devices

        self.device_list.clear()

        for device in devices:

            self.device_list.addItem(
                str(device)
            )

        if devices:

            self.device_list.setCurrentRow(0)

        self.log(
            f"Found {len(devices)} device(s)"
        )

        self.update_connection_controls(False)

    # ==================================================
    # Device selection
    # ==================================================

    def get_selected_device(self) -> Device | None:

        if self.manual_radio.isChecked():

            ip_address = (
                self.ip_address_input.text().strip()
            )

            port = self.control_port.value()

            if not ip_address:

                self.log("Enter an IP address")

                return None

            return Device(
                device_id=f"manual-{ip_address}:{port}",
                name="Manual device",
                ip_address=ip_address,
                port=port
            )

        index = self.device_list.currentRow()

        if index < 0 or index >= len(self.devices):

            self.log("Select a device first")

            return None

        return self.devices[index]

    # ==================================================
    # TCP connection
    # ==================================================

    def connect_device(self) -> None:

        try:

            device = self.get_selected_device()

            if device is None:
                return

            if self.tcp_client is not None:

                self.disconnect_device()

            client = TCPClient(device)

            self.tcp_client = client

            client.on_response = (
                lambda response:
                    self.response_received.emit(
                        client,
                        response
                    )
            )

            client.on_error = (
                lambda error:
                    self.log_received.emit(
                        f"TCP error: {error}"
                    )
            )

            client.on_disconnect = (
                lambda:
                    self.connection_lost.emit(client)
            )

            self.log(
                f"Connecting to "
                f"{device.ip_address}:{device.port}..."
            )

            client.connect()

            self.connection_label.setText(
                f"Connected: {device.ip_address}:"
                f"{device.port}"
            )

            self.update_connection_controls(True)

            self.log(f"Connected to {device}")

            self.send_simple_command(
                Command.get_status
            )

        except Exception as error:

            self.disconnect_device()

            self.log(
                f"Connection error: {error}"
            )

    def disconnect_device(self) -> None:

        self.stop_audio_server()

        if self.tcp_client is not None:

            client = self.tcp_client

            self.tcp_client = None

            client.on_response = None
            client.on_error = None
            client.on_disconnect = None

            client.disconnect()

        self.reset_connection_ui()

        self.log("Disconnected")

    def handle_disconnect(
        self,
        client: TCPClient
    ) -> None:

        if client is not self.tcp_client:
            return

        self.disconnect_device()

    def reset_connection_ui(self) -> None:

        self.connection_label.setText(
            "Connection: Disconnected"
        )

        self.state_label.setText("Unknown")
        self.source_label.setText("Unknown")
        self.format_label.setText("Unknown")
        self.uptime_label.setText("Unknown")

        self.volume_label.setText(
            "Volume: Unknown"
        )

        self.server_ip_label.setText(
            "Server IP: Automatic"
        )

        self.update_connection_controls(False)

    # ==================================================
    # Command transmission
    # ==================================================

    def send_simple_command(
        self,
        factory
    ) -> bool:

        client = self.tcp_client

        if client is None or not client.is_connected():

            self.log("Device is not connected")

            return False

        try:

            command = factory(
                client.next_request_id()
            )

            return self.send_command(command)

        except Exception as error:

            self.log(
                f"Command error: {error}"
            )

            return False

    def send_command(
        self,
        command: Command
    ) -> bool:

        client = self.tcp_client

        if client is None or not client.is_connected():

            self.log("Device is not connected")

            return False

        try:

            self.log(
                f"TX: {command.to_json()}"
            )

            client.send_command(command)

            return True

        except Exception as error:

            self.log(
                f"Send error: {error}"
            )

            return False

    # ==================================================
    # Local audio file
    # ==================================================

    def select_audio_file(self) -> None:

        file_path, _ = QFileDialog.getOpenFileName(
            self,
            "Select audio file",
            "",
            "Audio files (*.mp3 *.aac *.pcm);;"
            "All files (*)"
        )

        if not file_path:
            return

        path = Path(file_path)

        try:

            file_size = path.stat().st_size

            if file_size <= 0:
                raise ValueError("Audio file is empty")

            if file_size > 0xFFFFFFFF:
                raise ValueError("Audio file is too large")

        except (OSError, ValueError) as error:

            self.log(f"File error: {error}")

            return

        self.selected_audio_file = file_path

        self.audio_file_input.setText(
            file_path
        )

        self.file_size_label.setText(
            f"File size: "
            f"{file_size / (1024 * 1024):.2f} MiB"
        )

        # Select codec based on file extension.

        codec_map = {
            ".mp3": Codec.MP3,
            ".aac": Codec.AAC,
            ".pcm": Codec.PCM
        }

        codec = codec_map.get(
            path.suffix.lower()
        )

        if codec is not None:

            index = self.codec_combo.findData(
                int(codec)
            )

            if index >= 0:

                self.codec_combo.setCurrentIndex(
                    index
                )

        self.log(
            f"Selected audio file: {path.name}"
        )

    # ==================================================
    # Local IP detection
    # ==================================================

    @staticmethod
    def get_local_ip(
        remote_ip: str
    ) -> str:

        with socket.socket(
            socket.AF_INET,
            socket.SOCK_DGRAM
        ) as sock:

            sock.connect(
                (remote_ip, 9001)
            )

            return sock.getsockname()[0]

    # ==================================================
    # Local audio server
    # ==================================================

    def play_local_file(self) -> None:

        client = self.tcp_client

        if client is None or not client.is_connected():

            self.log("Device is not connected")

            return

        if self.selected_audio_file is None:

            self.log("Select an audio file first")

            return

        try:

            codec = Codec(
                self.codec_combo.currentData()
            )

            path = Path(
                self.selected_audio_file
            )

            codec_map = {
                ".mp3": Codec.MP3,
                ".aac": Codec.AAC,
                ".pcm": Codec.PCM
            }

            expected_codec = codec_map.get(
                path.suffix.lower()
            )

            if expected_codec is None:

                raise ValueError(
                    "Unsupported local audio format"
                )

            if codec != expected_codec:

                raise ValueError(
                    "Selected codec does not match file type"
                )

            remote_ip = client.device.ip_address

            local_ip = self.get_local_ip(
                remote_ip
            )

            port = self.audio_server_port.value()

            # Stop the previous playback and server.

            if self.audio_server is not None:

                if not self.send_simple_command(
                    Command.stop
                ):
                    return

                self.stop_audio_server()

                if self.audio_server is not None:
                    return

            server = AudioServer(
                file_path=self.selected_audio_file,
                host=local_ip,
                port=port,
                allowed_client_ip=remote_ip
            )

            server.on_log = (
                self.log_received.emit
            )

            server.start()

            self.audio_server = server

            self.server_ip_label.setText(
                f"Server IP: {local_ip}"
            )

            self.audio_server_state.setText(
                f"Listening on {local_ip}:{port}"
            )

            self.stop_server_button.setEnabled(
                True
            )

            # Tell ESP32 where to obtain audio data.

            sent = self.send_simple_command(
                lambda req_id:
                    Command.play_tcp_stream(
                        req_id,
                        local_ip,
                        port,
                        codec
                    )
            )

            if not sent:

                self.stop_audio_server()

                return

            self.log(
                "Waiting for ESP32 audio connection..."
            )

        except Exception as error:

            self.stop_audio_server()

            self.log(
                f"Audio playback error: {error}"
            )

    def stop_audio_server(self) -> None:

        server = self.audio_server

        if server is None:
            return

        server.stop()

        thread = server._thread

        if thread is not None and thread.is_alive():

            self.audio_server_state.setText(
                "Stopping..."
            )

            return

        self.update_audio_statistics()

        self.audio_server = None

        self.audio_server_state.setText(
            "Stopped"
        )

        self.audio_client_state.setText(
            "Disconnected"
        )

        self.stop_server_button.setEnabled(
            False
        )

    # ==================================================
    # Other audio sources
    # ==================================================

    def play_tcp_stream(self) -> None:

        host = self.stream_host.text().strip()

        port = self.stream_port.value()

        codec = Codec(
            self.codec_combo.currentData()
        )

        if not host:

            self.log(
                "Enter the TCP stream host address"
            )

            return

        sent = self.send_simple_command(
            lambda req_id:
                Command.play_tcp_stream(
                    req_id,
                    host,
                    port,
                    codec
                )
        )

        if sent:

            self.stop_audio_server()

    def play_net_radio(self) -> None:

        url = self.radio_url.text().strip()

        codec = Codec(
            self.codec_combo.currentData()
        )

        try:

            parsed = urlparse(url)

            if (
                parsed.scheme not in ("http", "https")
                or not parsed.hostname
                or any(ch.isspace() for ch in url)
            ):

                raise ValueError(
                    "Enter a valid HTTP or HTTPS URL"
                )

        except ValueError as error:

            self.log(str(error))

            return

        sent = self.send_simple_command(
            lambda req_id:
                Command.play_net_radio(
                    req_id,
                    url,
                    codec
                )
        )

        if sent:

            self.stop_audio_server()

    def play_i2s(self) -> None:

        sent = self.send_simple_command(
            Command.play_i2s_din
        )

        if sent:

            self.stop_audio_server()

    def stop_playback(self) -> None:

        self.send_simple_command(
            Command.stop
        )

        self.stop_audio_server()

    # ==================================================
    # Volume control
    # ==================================================

    def set_volume(self) -> None:

        volume = self.volume_slider.value()

        self.send_simple_command(
            lambda req_id:
                Command.set_volume(
                    req_id,
                    volume
                )
        )

    def update_volume_display(
        self,
        volume: int
    ) -> None:

        if not 0 <= volume <= 100:
            return

        previous_state = self.volume_slider.blockSignals(
            True
        )

        try:

            self.volume_slider.setValue(
                volume
            )

        finally:

            self.volume_slider.blockSignals(
                previous_state
            )

        self.volume_label.setText(
            f"Volume: {volume}"
        )

    # ==================================================
    # Audio statistics
    # ==================================================

    def update_audio_statistics(self) -> None:

        server = self.audio_server

        if server is None:
            return

        stats = server.get_stats()

        if server.is_running():

            self.audio_server_state.setText(
                f"Listening on "
                f"{server.host}:{server.port}"
            )

        else:

            self.audio_server_state.setText(
                "Stopped"
            )

        if stats.is_connected:

            self.audio_client_state.setText(
                "Connected"
            )

        else:

            self.audio_client_state.setText(
                "Disconnected"
            )

        if stats.eof_reached:

            self.audio_client_state.setText(
                "End of file reached"
            )

        self.transferred_label.setText(
            f"{stats.get_transferred_mib():.2f} MiB"
        )

        self.chunks_label.setText(
            f"{stats.chunks_completed} / "
            f"{stats.chunks_requested}"
        )

        self.offset_label.setText(
            f"{stats.current_offset} B"
        )

        self.chunk_size_label.setText(
            f"{stats.last_chunk_size} B"
        )

        errors = (
            stats.protocol_errors
            + stats.socket_errors
            + stats.file_errors
        )

        self.errors_label.setText(
            str(errors)
        )

        progress = stats.get_progress(
            server.get_file_size()
        )

        self.audio_progress.setValue(
            int(progress)
        )

    # ==================================================
    # Response handling
    # ==================================================

    def handle_response(
        self,
        client: TCPClient,
        response: Response
    ) -> None:

        if client is not self.tcp_client:
            return

        self.log(
            f"RX: {response.response_type.value} "
            f"{response.data}"
        )

        if response.response_type == ResponseType.STATUS:

            self.handle_status(response)

        elif response.response_type == ResponseType.ACK:

            self.log(
                f"Command acknowledged "
                f"(ID: {response.req_id})"
            )

        elif response.response_type == ResponseType.ERROR:

            self.log(
                f"Device reported error: "
                f"{response.get_error_message()}"
            )

        elif response.response_type == ResponseType.EVENT:

            self.handle_event(response)

        elif response.response_type == ResponseType.DIAG:

            self.handle_diagnostics(response)

        else:

            self.log("Unknown response type")

    # ==================================================
    # Device status
    # ==================================================

    def handle_status(
        self,
        response: Response
    ) -> None:

        client = self.tcp_client

        if client is None:
            return

        try:

            status = response.to_device_status()

            client.device.update_status(
                status
            )

            self.state_label.setText(
                status.app_state.name
            )

            self.update_volume_display(
                status.volume
            )

            audio_format = status.audio_format

            self.format_label.setText(
                f"{audio_format.sample_rate} Hz, "
                f"{audio_format.channels} ch, "
                f"{audio_format.bits} bit"
            )

            self.uptime_label.setText(
                self.format_uptime(
                    status.uptime_ms
                )
            )

            if status.tcp_stream.active:

                tcp = status.tcp_stream

                self.source_label.setText(
                    f"TCP stream "
                    f"({tcp.host}:{tcp.port}, "
                    f"{tcp.codec.name})"
                )

            elif status.net_radio.active:

                self.source_label.setText(
                    "Internet radio"
                )

            else:

                self.source_label.setText(
                    "No active TCP or radio stream"
                )

        except (ValueError, KeyError, TypeError) as error:

            self.log(
                f"Status parsing error: {error}"
            )

    # ==================================================
    # Event handling
    # ==================================================

    def handle_event(
        self,
        response: Response
    ) -> None:

        event = response.get_event_name()

        data = response.data

        client = self.tcp_client

        if client is None:
            return

        status = client.device.status

        try:

            if event == "pipe_state":

                state = AppState(
                    data["state"]
                )

                self.state_label.setText(
                    state.name
                )

                if status is not None:

                    status.app_state = state

                self.log(
                    f"Playback state: {state.name}"
                )

            elif event == "vol_changed":

                volume = int(
                    data["vol"]
                )

                if status is not None:

                    status.volume = volume

                self.update_volume_display(
                    volume
                )

                self.log(
                    f"Volume changed to {volume}"
                )

            elif event == "pipe_fmt":

                self.send_simple_command(
                    Command.get_status
                )

            elif event == "pipe_eos":

                self.log(
                    "End of audio stream"
                )

                self.stop_audio_server()

            elif event == "pipe_err":

                self.log(
                    f"Pipeline error: "
                    f"{data.get('code')}"
                )

            elif event == "srv_client_new":

                self.log(
                    f"New TCP client connected "
                    f"(FD: {data.get('fd')})"
                )

            elif event == "srv_client_del":

                self.log(
                    f"TCP client disconnected "
                    f"(FD: {data.get('fd')})"
                )

            elif event == "wifi_conn":

                self.log("ESP32 Wi-Fi connected")

            elif event == "wifi_disc":

                self.log("ESP32 Wi-Fi disconnected")

            elif event == "wifi_got_ip":

                self.log("ESP32 obtained IP address")

            elif event == "wifi_lost_ip":

                self.log("ESP32 lost IP address")

            else:

                self.log(
                    f"Device event: {event}"
                )

        except (ValueError, KeyError, TypeError) as error:

            self.log(
                f"Event parsing error: {error}"
            )

    # ==================================================
    # Diagnostics
    # ==================================================

    def handle_diagnostics(
        self,
        response: Response
    ) -> None:

        self.log("Device diagnostics:")

        for key, value in response.data.items():

            self.log(
                f"{key}: {value}"
            )

    # ==================================================
    # Utilities
    # ==================================================

    @staticmethod
    def format_uptime(
        uptime_ms: int
    ) -> str:

        total_seconds = uptime_ms // 1000

        hours, remainder = divmod(
            total_seconds,
            3600
        )

        minutes, seconds = divmod(
            remainder,
            60
        )

        return (
            f"{hours:02d}:"
            f"{minutes:02d}:"
            f"{seconds:02d}"
        )

    def log(self, message: str) -> None:

        self.log_output.appendPlainText(
            message
        )

    # ==================================================
    # Application shutdown
    # ==================================================

    def closeEvent(self, event) -> None:

        self.stats_timer.stop()

        self.disconnect_device()

        event.accept()