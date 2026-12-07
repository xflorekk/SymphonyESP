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
from ..models.enums import Codec, AppState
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
        self.resize(800, 750)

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
        self.control_port.setValue(9001)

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

        manual_layout = QHBoxLayout(
            self.manual_widget
        )

        self.ip_address_input = QLineEdit()

        self.ip_address_input.setPlaceholderText(
            "192.168.0.45"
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

        self.state_label = QLabel(
            "State: Unknown"
        )

        self.source_label = QLabel(
            "Source: Unknown"
        )

        self.format_label = QLabel(
            "Audio format: Unknown"
        )

        self.uptime_label = QLabel(
            "Uptime: Unknown"
        )

        layout.addWidget(self.connection_label)
        layout.addWidget(self.state_label)
        layout.addWidget(self.source_label)
        layout.addWidget(self.format_label)
        layout.addWidget(self.uptime_label)

        # Playback controls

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
            lambda: self.send_simple_command(
                Command.stop
            )
        )

        self.resume_button.clicked.connect(
            lambda: self.send_simple_command(
                Command.resume
            )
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

        self.volume_button = QPushButton("Set volume")

        self.volume_button.clicked.connect(
            self.set_volume
        )

        volume_layout.addWidget(self.volume_label)
        volume_layout.addWidget(self.volume_slider)
        volume_layout.addWidget(self.volume_button)

        layout.addLayout(volume_layout)

        # Codec selection

        codec_layout = QHBoxLayout()

        self.codec_combo = QComboBox()

        for codec in (
            Codec.MP3,
            Codec.AAC,
            Codec.PCM,
            Codec.NONE
        ):
            self.codec_combo.addItem(
                codec.name,
                codec
            )

        codec_layout.addWidget(QLabel("Codec:"))
        codec_layout.addWidget(self.codec_combo)

        layout.addLayout(codec_layout)

        # TCP audio stream

        stream_layout = QHBoxLayout()

        self.stream_host = QLineEdit()

        self.stream_host.setPlaceholderText(
            "Stream host IP address"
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

        stream_layout.addWidget(QLabel("TCP stream:"))
        stream_layout.addWidget(self.stream_host)
        stream_layout.addWidget(self.stream_port)
        stream_layout.addWidget(self.stream_button)

        layout.addLayout(stream_layout)

        # Internet radio

        radio_layout = QHBoxLayout()

        self.radio_url = QLineEdit()

        self.radio_url.setPlaceholderText(
            "http://example.com/stream"
        )

        self.radio_button = QPushButton("Play radio")

        self.radio_button.clicked.connect(
            self.play_net_radio
        )

        radio_layout.addWidget(QLabel("Radio URL:"))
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

    # ==================================================
    # Connection mode
    # ==================================================

    def update_connection_mode(self) -> None:

        use_ssdp = self.ssdp_radio.isChecked()

        self.discovery_widget.setVisible(use_ssdp)

        self.manual_widget.setVisible(
            not use_ssdp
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

        self.ssdp_radio.setEnabled(
            not connected
        )

        self.manual_radio.setEnabled(
            not connected
        )

        self.control_port.setEnabled(
            not connected
        )

        self.ip_address_input.setEnabled(
            not connected
        )

        self.device_list.setEnabled(
            not connected
        )

        self.discover_button.setEnabled(
            not connected
        )

        controls = [
            self.play_button,
            self.pause_button,
            self.stop_button,
            self.resume_button,
            self.volume_slider,
            self.volume_button,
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

        control_port = self.control_port.value()

        threading.Thread(
            target=self._discovery_worker,
            args=(control_port,),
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

        self.log(
            f"Found {len(devices)} device(s)"
        )

        if devices:

            self.device_list.setCurrentRow(0)

        else:

            self.log(
                "No Symphony devices found"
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

        except ValueError as error:

            self.log(
                f"Invalid device: {error}"
            )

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

            self.log(
                f"Connected to {device}"
            )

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

            client = self.tcp_client

            self.tcp_client = None

            client.on_disconnect = None

            client.disconnect()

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

        self.source_label.setText(
            "Source: Unknown"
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

    # ==================================================
    # Command transmission
    # ==================================================

    def send_simple_command(
        self,
        factory
    ) -> None:

        client = self.tcp_client

        if client is None or not client.is_connected():

            self.log(
                "Device is not connected"
            )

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

            self.log(
                "Device is not connected"
            )

            return

        try:

            self.log(
                f"TX: {command.to_json()}"
            )

            self.tcp_client.send_command(
                command
            )

        except Exception as error:

            self.log(
                f"Send error: {error}"
            )

    # ==================================================
    # Audio controls
    # ==================================================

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

        if not host:

            self.log(
                "Enter the TCP stream host address"
            )

            return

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

        if not url:

            self.log(
                "Enter the radio stream URL"
            )

            return

        self.send_simple_command(
            lambda req_id: Command.play_net_radio(
                req_id,
                url,
                codec
            )
        )

    # ==================================================
    # Response handling
    # ==================================================

    def handle_response(
        self,
        response: Response
    ) -> None:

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

            self.log(
                "Unknown response type"
            )

    # ==================================================
    # Device status
    # ==================================================

    def handle_status(
        self,
        response: Response
    ) -> None:

        client = self.tcp_client

        if client is None or not client.is_connected():
            return

        try:

            status = response.to_device_status()

            client.device.update_status(
                status
            )

            # Application state

            self.state_label.setText(
                f"State: {status.app_state.name}"
            )

            # Audio volume

            self.update_volume_display(
                status.volume
            )

            # Audio format

            audio_format = status.audio_format

            self.format_label.setText(
                f"Audio format: "
                f"{audio_format.sample_rate} Hz, "
                f"{audio_format.channels} ch, "
                f"{audio_format.bits} bit"
            )

            # Device uptime

            self.uptime_label.setText(
                f"Uptime: "
                f"{self.format_uptime(status.uptime_ms)}"
            )

            # Active audio source

            if status.tcp_stream.active:

                tcp = status.tcp_stream

                self.source_label.setText(
                    f"Source: TCP stream "
                    f"({tcp.host}:{tcp.port}, "
                    f"{tcp.codec.name})"
                )

            elif status.net_radio.active:

                radio = status.net_radio

                self.source_label.setText(
                    f"Source: Internet radio "
                    f"({radio.codec.name})"
                )

            else:

                self.source_label.setText(
                    "Source: No TCP or radio stream"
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

        if client is None or not client.is_connected():
            return

        status = client.device.status

        try:

            # Pipeline state changed

            if event == "pipe_state":

                state = AppState(
                    data["state"]
                )

                if status is not None:

                    status.app_state = state

                self.state_label.setText(
                    f"State: {state.name}"
                )

                self.log(
                    f"Playback state changed: "
                    f"{state.name}"
                )

            # Audio volume changed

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

            # Audio format changed

            elif event == "pipe_fmt":

                self.log(
                    "Audio format changed"
                )

                self.send_simple_command(
                    Command.get_status
                )

            # End of audio stream

            elif event == "pipe_eos":

                self.log(
                    "End of audio stream"
                )

            # Pipeline error

            elif event == "pipe_err":

                error_code = data.get(
                    "code",
                    "Unknown"
                )

                self.log(
                    f"Pipeline error: {error_code}"
                )

            # Wi-Fi connected

            elif event == "wifi_conn":

                self.log(
                    "ESP32 Wi-Fi connected"
                )

            # Wi-Fi disconnected

            elif event == "wifi_disc":

                self.log(
                    "ESP32 Wi-Fi disconnected"
                )

            # Wi-Fi obtained IP address

            elif event == "wifi_got_ip":

                self.log(
                    "ESP32 obtained an IP address"
                )

            # Wi-Fi lost IP address

            elif event == "wifi_lost_ip":

                self.log(
                    "ESP32 lost its IP address"
                )

            # New TCP client

            elif event == "srv_client_new":

                client_fd = data.get(
                    "fd",
                    "Unknown"
                )

                self.log(
                    f"New TCP client connected "
                    f"(FD: {client_fd})"
                )

            # TCP client disconnected

            elif event == "srv_client_del":

                client_fd = data.get(
                    "fd",
                    "Unknown"
                )

                self.log(
                    f"TCP client disconnected "
                    f"(FD: {client_fd})"
                )

            # System destroy request

            elif event == "destroy_req":

                self.log(
                    "ESP32 system destroy requested"
                )

            # Unknown event

            else:

                self.log(
                    f"Unhandled event: {event}"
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

        data = response.data

        self.log("Device diagnostics:")

        if "cmd_cnt" in data:

            self.log(
                f"Command count: {data['cmd_cnt']}"
            )

        if "evt_cnt" in data:

            self.log(
                f"Event count: {data['evt_cnt']}"
            )

        if "err_cnt" in data:

            self.log(
                f"Error count: {data['err_cnt']}"
            )

    # ==================================================
    # Utility methods
    # ==================================================

    def update_volume_display(
        self,
        volume: int
    ) -> None:

        if not 0 <= volume <= 100:

            self.log(
                f"Invalid received volume: {volume}"
            )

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

    # ==================================================
    # Communication log
    # ==================================================

    def log(
        self,
        message: str
    ) -> None:

        self.log_output.append(
            message.replace("&", "&amp;")
                   .replace("<", "&lt;")
                   .replace(">", "&gt;")
        )

    # ==================================================
    # Application shutdown
    # ==================================================

    def closeEvent(self, event) -> None:

        if self.tcp_client is not None:

            client = self.tcp_client

            self.tcp_client = None

            client.on_response = None
            client.on_error = None
            client.on_disconnect = None

            client.disconnect()

        event.accept()