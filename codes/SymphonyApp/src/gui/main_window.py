import threading

from PySide6.QtCore import Qt, Signal

from PySide6.QtWidgets import (
    QMainWindow,
    QWidget,
    QVBoxLayout,
    QHBoxLayout,
    QPushButton,
    QListWidget,
    QLabel,
    QSlider,
    QTextEdit,
    QSpinBox,
    QLineEdit,
    QComboBox,
    QRadioButton,
    QButtonGroup
)

from ..models.device import Device
from ..models.enums import Codec
from ..network.ssdp_client import SSDPClient
from ..network.tcp_client import TCPClient
from ..protocol.command import Command
from ..protocol.response import Response, ResponseType


class MainWindow(QMainWindow):

    devices_found = Signal(object)
    response_received = Signal(object)
    log_received = Signal(str)
    connection_lost = Signal()

    def __init__(self):
        super().__init__()

        self.devices: list[Device] = []
        self.tcp_client: TCPClient | None = None

        self.setWindowTitle("SymphonyApp")
        self.resize(800, 700)

        self.devices_found.connect(self.show_devices)
        self.response_received.connect(self.handle_response)
        self.log_received.connect(self.log)
        self.connection_lost.connect(self.handle_disconnect)

        self.setup_ui()

    def setup_ui(self) -> None:
        central_widget = QWidget()
        self.setCentralWidget(central_widget)

        layout = QVBoxLayout(central_widget)

        # Application title

        title = QLabel("SymphonyApp")
        title.setStyleSheet(
            "font-size: 24px; font-weight: bold;"
        )

        layout.addWidget(title)

        # Connection mode

        mode_layout = QHBoxLayout()

        self.ssdp_radio = QRadioButton("SSDP Discovery")
        self.manual_radio = QRadioButton("Manual IP")

        self.connection_mode = QButtonGroup(self)

        self.connection_mode.addButton(self.ssdp_radio)
        self.connection_mode.addButton(self.manual_radio)

        self.ssdp_radio.setChecked(True)

        mode_layout.addWidget(QLabel("Connection mode:"))
        mode_layout.addWidget(self.ssdp_radio)
        mode_layout.addWidget(self.manual_radio)

        layout.addLayout(mode_layout)

        # TCP control port

        port_layout = QHBoxLayout()

        self.control_port = QSpinBox()
        self.control_port.setRange(1, 65535)
        self.control_port.setValue(5000)

        port_layout.addWidget(QLabel("TCP control port:"))
        port_layout.addWidget(self.control_port)

        layout.addLayout(port_layout)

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

        discovery_layout.addWidget(self.discover_button)
        discovery_layout.addWidget(self.device_list)

        layout.addWidget(self.discovery_widget)

        # Manual IP configuration

        self.manual_widget = QWidget()

        manual_layout = QHBoxLayout(self.manual_widget)

        self.ip_address_input = QLineEdit()

        self.ip_address_input.setPlaceholderText(
            "192.168.1.100"
        )

        manual_layout.addWidget(QLabel("IP address:"))
        manual_layout.addWidget(self.ip_address_input)

        layout.addWidget(self.manual_widget)

        self.ssdp_radio.toggled.connect(
            self.update_connection_mode
        )

        # Connection controls

        connection_layout = QHBoxLayout()

        self.connect_button = QPushButton("Connect")
        self.disconnect_button = QPushButton("Disconnect")

        self.connect_button.clicked.connect(
            self.connect_device
        )

        self.disconnect_button.clicked.connect(
            self.disconnect_device
        )

        connection_layout.addWidget(self.connect_button)
        connection_layout.addWidget(self.disconnect_button)

        layout.addLayout(connection_layout)

        # Device status

        self.connection_label = QLabel(
            "Connection: Disconnected"
        )

        self.state_label = QLabel("State: Unknown")
        self.format_label = QLabel("Audio format: Unknown")
        self.uptime_label = QLabel("Uptime: Unknown")

        layout.addWidget(self.connection_label)
        layout.addWidget(self.state_label)
        layout.addWidget(self.format_label)
        layout.addWidget(self.uptime_label)

        # Playback controls

        playback_layout = QHBoxLayout()

        self.play_button = QPushButton("Play")
        self.pause_button = QPushButton("Pause")
        self.stop_button = QPushButton("Stop")
        self.resume_button = QPushButton("Resume")

        self.play_button.clicked.connect(
            lambda: self.send_simple_command(Command.play)
        )

        self.pause_button.clicked.connect(
            lambda: self.send_simple_command(Command.pause)
        )

        self.stop_button.clicked.connect(
            lambda: self.send_simple_command(Command.stop)
        )

        self.resume_button.clicked.connect(
            lambda: self.send_simple_command(Command.resume)
        )

        playback_layout.addWidget(self.play_button)
        playback_layout.addWidget(self.pause_button)
        playback_layout.addWidget(self.stop_button)
        playback_layout.addWidget(self.resume_button)

        layout.addLayout(playback_layout)

        # Volume controls

        volume_layout = QHBoxLayout()

        self.volume_label = QLabel("Volume: Unknown")

        self.volume_slider = QSlider(
            Qt.Orientation.Horizontal
        )

        self.volume_slider.setRange(0, 100)
        self.volume_slider.setValue(50)

        self.volume_slider.valueChanged.connect(
            lambda value: self.volume_label.setText(
                f"Volume: {value}"
            )
        )

        self.volume_slider.sliderReleased.connect(
            self.set_volume
        )

        volume_layout.addWidget(self.volume_label)
        volume_layout.addWidget(self.volume_slider)

        layout.addLayout(volume_layout)

        # Codec selection

        codec_layout = QHBoxLayout()

        self.codec_combo = QComboBox()

        for codec in (Codec.MP3, Codec.AAC, Codec.PCM):
            self.codec_combo.addItem(codec.name, codec)

        codec_layout.addWidget(QLabel("Codec:"))
        codec_layout.addWidget(self.codec_combo)

        layout.addLayout(codec_layout)

        # TCP audio stream

        stream_layout = QHBoxLayout()

        self.stream_host = QLineEdit()

        self.stream_host.setPlaceholderText(
            "Stream host"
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

        stream_layout.addWidget(self.stream_host)
        stream_layout.addWidget(self.stream_port)
        stream_layout.addWidget(self.stream_button)

        layout.addLayout(stream_layout)

        # Internet radio

        radio_layout = QHBoxLayout()

        self.radio_url = QLineEdit()

        self.radio_url.setPlaceholderText(
            "Radio URL"
        )

        self.radio_button = QPushButton("Play radio")

        self.radio_button.clicked.connect(
            self.play_net_radio
        )

        radio_layout.addWidget(self.radio_url)
        radio_layout.addWidget(self.radio_button)

        layout.addLayout(radio_layout)

        # I2S input

        self.i2s_button = QPushButton("Play I2S input")

        self.i2s_button.clicked.connect(
            lambda: self.send_simple_command(
                Command.play_i2s_din
            )
        )

        layout.addWidget(self.i2s_button)

        # Status and diagnostics

        status_layout = QHBoxLayout()

        self.status_button = QPushButton("Get status")
        self.diag_button = QPushButton("Get diagnostics")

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

        layout.addLayout(status_layout)

        # Communication log

        self.log_output = QTextEdit()
        self.log_output.setReadOnly(True)

        self.clear_log_button = QPushButton("Clear log")

        self.clear_log_button.clicked.connect(
            self.log_output.clear
        )

        layout.addWidget(QLabel("Communication log:"))
        layout.addWidget(self.log_output)
        layout.addWidget(self.clear_log_button)

        # Initial UI state

        self.update_connection_mode()
        self.update_connection_controls(False)

    def update_connection_mode(self) -> None:
        use_ssdp = self.ssdp_radio.isChecked()

        self.discovery_widget.setVisible(use_ssdp)
        self.manual_widget.setVisible(not use_ssdp)

    def update_connection_controls(
        self,
        connected: bool
    ) -> None:

        self.connect_button.setEnabled(not connected)
        self.disconnect_button.setEnabled(connected)

        self.ssdp_radio.setEnabled(not connected)
        self.manual_radio.setEnabled(not connected)
        self.control_port.setEnabled(not connected)

        self.ip_address_input.setEnabled(not connected)
        self.device_list.setEnabled(not connected)

        self.discover_button.setEnabled(
            not connected
        )

        controls = [
            self.play_button,
            self.pause_button,
            self.stop_button,
            self.resume_button,
            self.volume_slider,
            self.codec_combo,
            self.stream_host,
            self.stream_port,
            self.stream_button,
            self.radio_url,
            self.radio_button,
            self.i2s_button,
            self.status_button,
            self.diag_button
        ]

        for control in controls:
            control.setEnabled(connected)

    def discover_devices(self) -> None:
        self.discover_button.setEnabled(False)
        self.connect_button.setEnabled(False)
        self.ssdp_radio.setEnabled(False)
        self.manual_radio.setEnabled(False)
        self.control_port.setEnabled(False)

        self.device_list.clear()
        self.devices.clear()

        self.log("Searching for devices...")

        control_port = self.control_port.value()

        threading.Thread(
            target=self._discovery_worker,
            args=(control_port,),
            daemon=True
        ).start()

    def _discovery_worker(self, port: int) -> None:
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
            self.device_list.addItem(str(device))

        self.log(
            f"Found {len(devices)} device(s)"
        )

        if devices:
            self.device_list.setCurrentRow(0)
        else:
            self.log("No Symphony devices found")

        self.update_connection_controls(False)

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

    def connect_device(self) -> None:
        try:
            device = self.get_selected_device()

        except ValueError as error:
            self.log(f"Invalid device: {error}")
            return

        if device is None:
            return

        try:
            if self.tcp_client is not None:
                self.disconnect_device()

            self.log(
                f"Connecting to "
                f"{device.ip_address}:{device.port}..."
            )

            self.tcp_client = TCPClient(device)

            self.tcp_client.on_response = (
                self.response_received.emit
            )

            self.tcp_client.on_error = (
                lambda error: self.log_received.emit(
                    f"TCP error: {error}"
                )
            )

            self.tcp_client.on_disconnect = (
                self.connection_lost.emit
            )

            self.tcp_client.connect()

            self.connection_label.setText(
                f"Connection: {device.name} "
                f"({device.ip_address}:{device.port})"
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
        if self.tcp_client is not None:

            self.tcp_client.disconnect()
            self.tcp_client = None

        self.handle_disconnect()

    def handle_disconnect(self) -> None:
        if (
            self.tcp_client is not None
            and self.tcp_client.is_connected()
        ):
            return

        self.connection_label.setText(
            "Connection: Disconnected"
        )

        self.state_label.setText(
            "State: Unknown"
        )

        self.format_label.setText(
            "Audio format: Unknown"
        )

        self.uptime_label.setText(
            "Uptime: Unknown"
        )

        self.volume_label.setText(
            "Volume: Unknown"
        )

        self.update_connection_controls(False)

        self.log("Disconnected")

    def send_simple_command(self, factory) -> None:
        client = self.tcp_client

        if client is None or not client.is_connected():
            self.log("Device is not connected")
            return

        try:
            command = factory(
                client.next_request_id()
            )

            self.send_command(command)

        except Exception as error:
            self.log(
                f"Command error: {error}"
            )

    def send_command(
        self,
        command: Command
    ) -> None:

        if (
            self.tcp_client is None
            or not self.tcp_client.is_connected()
        ):
            self.log("Device is not connected")
            return

        try:
            self.tcp_client.send_command(command)

            self.log(
                f"TX: {command.to_json()}"
            )

        except Exception as error:
            self.log(
                f"Send error: {error}"
            )

    def set_volume(self) -> None:
        volume = self.volume_slider.value()

        self.send_simple_command(
            lambda req_id: Command.set_volume(
                req_id,
                volume
            )
        )

    def play_tcp_stream(self) -> None:
        host = self.stream_host.text().strip()

        port = self.stream_port.value()

        codec = Codec(
            self.codec_combo.currentData()
        )

        self.send_simple_command(
            lambda req_id: Command.play_tcp_stream(
                req_id,
                host,
                port,
                codec
            )
        )

    def play_net_radio(self) -> None:
        url = self.radio_url.text().strip()

        codec = Codec(
            self.codec_combo.currentData()
        )

        self.send_simple_command(
            lambda req_id: Command.play_net_radio(
                req_id,
                url,
                codec
            )
        )

    def handle_response(
        self,
        response: Response
    ) -> None:

        self.log(
            f"RX: {response.response_type.value} "
            f"{response.data}"
        )

        if response.response_type == ResponseType.STATUS:
            try:
                status = response.to_device_status()

                if (
                    self.tcp_client is not None
                    and self.tcp_client.is_connected()
                ):

                    self.tcp_client.device.update_status(
                        status
                    )

                    self.state_label.setText(
                        f"State: {status.app_state.name}"
                    )

                    self.volume_slider.setValue(
                        status.volume
                    )

                    self.volume_label.setText(
                        f"Volume: {status.volume}"
                    )

                    audio = status.audio_format

                    self.format_label.setText(
                        f"Audio format: "
                        f"{audio.sample_rate} Hz, "
                        f"{audio.channels} ch, "
                        f"{audio.bits} bit"
                    )

                    self.uptime_label.setText(
                        f"Uptime: "
                        f"{status.get_uptime_seconds():.1f} s"
                    )

            except (ValueError, KeyError, TypeError) as error:
                self.log(
                    f"Status parsing error: {error}"
                )

        elif response.response_type == ResponseType.ACK:
            self.log(
                f"Command acknowledged "
                f"(ID: {response.req_id})"
            )

        elif response.response_type == ResponseType.ERROR:
            self.log(
                f"Device reported error: "
                f"{response.data}"
            )

    def log(self, message: str) -> None:
        self.log_output.append(
            message.replace("&", "&amp;")
                   .replace("<", "&lt;")
                   .replace(">", "&gt;")
        )

    def closeEvent(self, event) -> None:
        if self.tcp_client is not None:
            self.tcp_client.disconnect()

        event.accept()