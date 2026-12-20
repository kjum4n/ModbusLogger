using System;
using System.IO.Ports;
using System.Diagnostics;
using System.Net.Sockets;
using System.Text;
using System.Windows.Forms;

namespace ModbusWirelessBridge;

static class Program
{
    [STAThread]
    static void Main() { ApplicationConfiguration.Initialize(); Application.Run(new MainWindow()); }
}

sealed class MainWindow : Form
{
    readonly TextBox host = new() { Text = "192.168.4.1", Width = 130 };
    readonly NumericUpDown tcpPort = new() { Minimum = 1, Maximum = 65535, Value = 1502, Width = 75 };
    readonly ComboBox com = new() { Width = 95, DropDownStyle = ComboBoxStyle.DropDown };
    readonly ComboBox baud = new() { Width = 95, DropDownStyle = ComboBoxStyle.DropDownList };
    readonly ComboBox format = new() { Width = 80, DropDownStyle = ComboBoxStyle.DropDownList };
    readonly Button connect = new() { Text = "Подключить", Width = 120 };
    readonly Button refresh = new() { Text = "Обновить COM", Width = 120 };
    readonly Button openWeb = new() { Text = "Открыть Web", Width = 120 };
    readonly Label state = new() { Text = "Отключено", AutoSize = true };
    readonly TextBox log = new() { Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, Dock = DockStyle.Fill };
    CancellationTokenSource? current;
    SerialPort? activeCom;
    TcpClient? activeTcp;
    readonly CheckBox retry = new(){ Text="Автоповтор", AutoSize=true };
    readonly NotifyIcon tray = new(){Icon=System.Drawing.SystemIcons.Application,Text="Modbus Logger"};
    readonly Label traffic = new(){AutoSize=true};
    readonly System.Windows.Forms.Timer timer = new(){Interval=500};
    long tx,rx;
    bool closing;
    readonly string prefs=Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),"ModbusLogger.settings");
    public MainWindow()
    {
        Text = "Modbus RTU Wi-Fi Transmitter · by Kjum4n";
        StartPosition = FormStartPosition.CenterScreen;
        AutoScaleMode = AutoScaleMode.Dpi;
        ClientSize = new System.Drawing.Size(810, 475);
        MinimumSize = new System.Drawing.Size(760, 420);

        // Fixed, docked rows: controls never overlap when Windows display scaling is increased.
        var main = new TableLayoutPanel {
            Dock = DockStyle.Fill, ColumnCount = 1, RowCount = 4,
            Padding = new Padding(14), BackColor = System.Drawing.SystemColors.Control
        };
        main.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        main.RowStyles.Add(new RowStyle(SizeType.Absolute, 96));
        main.RowStyles.Add(new RowStyle(SizeType.Absolute, 50));
        main.RowStyles.Add(new RowStyle(SizeType.Absolute, 40));
        main.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        Controls.Add(main);

        var connectionBox = new GroupBox { Text = "Параметры соединения", Dock = DockStyle.Fill, Padding = new Padding(10, 9, 10, 6) };
        var connectionGrid = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 5, RowCount = 2, Margin = Padding.Empty };
        foreach (var width in new float[] { 24, 13, 23, 20, 20 })
            connectionGrid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, width));
        connectionGrid.RowStyles.Add(new RowStyle(SizeType.Percent, 42));
        connectionGrid.RowStyles.Add(new RowStyle(SizeType.Percent, 58));
        var captions = new[] { "ESP32 IP", "TCP-порт", "COM-порт пары", "Скорость, бод", "Формат" };
        Control[] inputs = { host, tcpPort, com, baud, format };
        for (int i = 0; i < captions.Length; i++) {
            connectionGrid.Controls.Add(new Label { Text = captions[i], Dock = DockStyle.Fill, TextAlign = System.Drawing.ContentAlignment.BottomLeft }, i, 0);
            inputs[i].Dock = DockStyle.Fill;
            inputs[i].Margin = new Padding(2, 3, 8, 2);
            connectionGrid.Controls.Add(inputs[i], i, 1);
        }
        connectionBox.Controls.Add(connectionGrid);
        main.Controls.Add(connectionBox, 0, 0);

        var actionRow = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 5, RowCount = 1, Margin = new Padding(0, 5, 0, 4) };
        actionRow.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 138));
        actionRow.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 145));
        actionRow.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 145));
        actionRow.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 16));
        actionRow.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        refresh.Text = "Обновить COM";
        refresh.Dock = DockStyle.Fill;
        connect.Dock = DockStyle.Fill;
        openWeb.Dock = DockStyle.Fill;
        actionRow.Controls.Add(refresh, 0, 0);
        actionRow.Controls.Add(connect, 1, 0);
        actionRow.Controls.Add(openWeb, 2, 0);
        state.Dock = DockStyle.Fill;
        state.TextAlign = System.Drawing.ContentAlignment.MiddleLeft;
        state.AutoSize = false;
        actionRow.Controls.Add(state, 4, 0);
        main.Controls.Add(actionRow, 0, 1);

        var logBox = new GroupBox { Text = "Журнал работы", Dock = DockStyle.Fill, Padding = new Padding(8) };
        log.Dock = DockStyle.Fill;
        logBox.Controls.Add(log);
        main.Controls.Add(logBox, 0, 3);
        var options=new FlowLayoutPanel{Dock=DockStyle.Fill};
        var detect=new Button{Text="Найти ESP32",AutoSize=true};
        var startup=new CheckBox{Text="Автозапуск",AutoSize=true};
        const string runKey=@"Software\Microsoft\Windows\CurrentVersion\Run";
        using(var k=Microsoft.Win32.Registry.CurrentUser.OpenSubKey(runKey))
            startup.Checked=k?.GetValue("ModbusLoggerBridge")!=null;
        startup.CheckedChanged+=(_,_)=>{
            try{
                using var key=Microsoft.Win32.Registry.CurrentUser.CreateSubKey(runKey);
                if(startup.Checked)key.SetValue("ModbusLoggerBridge","\""+Application.ExecutablePath+"\"");
                else key.DeleteValue("ModbusLoggerBridge",false);
            }catch(Exception ex){Info(ex.Message);}
        };
        options.Controls.AddRange(new Control[]{retry,detect,startup,traffic});
        main.Controls.Add(options,0,2);
        detect.Click+=async (_,_)=>{
            if(current!=null)return;
            detect.Enabled=false;
            try{
                using var http=new System.Net.Http.HttpClient{Timeout=TimeSpan.FromSeconds(2)};
                foreach(var ip in new[]{host.Text.Trim(),"192.168.4.1"}.Distinct()){
                    if(!System.Net.IPAddress.TryParse(ip,out _))continue;
                    try{
                        var msg=await http.GetStringAsync($"http://{ip}/api/ftdi/status");
                        using var doc=System.Text.Json.JsonDocument.Parse(msg);
                        if(doc.RootElement.GetProperty("vid").GetInt32()!=1027)continue;
                        if(current==null)host.Text=ip;
                        Info(ip+" FTDI "+doc.RootElement.GetProperty("state").GetString());return;
                    }catch(Exception ex){Info(ip+" "+ex.Message);}
                }
                Info("Логгер по указанным адресам не найден");
            }finally{detect.Enabled=true;}
        };
        tray.DoubleClick+=(_,_)=>{Show();WindowState=FormWindowState.Normal;Activate();tray.Visible=false;};
        Resize+=(_,_)=>{if(WindowState==FormWindowState.Minimized){tray.Visible=true;Hide();}};
        timer.Tick+=(_,_)=>traffic.Text=$"TX {Interlocked.Read(ref tx)} Б   RX {Interlocked.Read(ref rx)} Б";
        timer.Start();

        foreach (var b in new[] { "1200", "2400", "4800", "9600", "19200", "38400", "57600", "115200" }) baud.Items.Add(b);
        baud.SelectedItem = "9600";
        foreach (var f in new[] { "8N1", "8N2", "8E1", "8O1", "7N1", "7N2", "7E1", "7O1" }) format.Items.Add(f);
        format.SelectedItem = "8N2";
        refresh.Click += (_, _) => RefreshPorts();
        openWeb.Click += (_, _) => OpenWebInterface();
        connect.Click += async (_, _) => await ConnectOrDisconnect();
        RefreshPorts();
        try{
            if(File.Exists(prefs)){
                var v=File.ReadAllLines(prefs);
                if(v.Length==6){host.Text=v[0];tcpPort.Value=int.Parse(v[1]);com.Text=v[2];baud.SelectedItem=v[3];format.SelectedItem=v[4];retry.Checked=v[5]=="1";}
            }
        }catch(Exception ex){Info(ex.Message);}
        FormClosing += (_, _) => {closing=true;timer.Stop();tray.Dispose();Disconnect();};
        Info("Подключитесь к Wi-Fi SSID: Modbus-Logger-XX (XX — последние 2 символа MAC Wi-Fi ESP32), Password: 12345678 Установите com0com и создайте пару COM, например COM11 ↔ COM12. Здесь выбирайте COM11, в ПО SLAVE устройства — COM12.");
    }
    void OpenWebInterface()
    {
        var address = host.Text.Trim();
        if (string.IsNullOrWhiteSpace(address)) { MessageBox.Show("Введите IP-адрес ESP32."); return; }
        if (!Uri.TryCreate("http://" + address + "/", UriKind.Absolute, out var uri) || uri.Host.Length == 0)
        { MessageBox.Show("Некорректный IP-адрес ESP32."); return; }
        try { Process.Start(new ProcessStartInfo(uri.AbsoluteUri) { UseShellExecute = true }); }
        catch (Exception ex) { MessageBox.Show("Не удалось открыть Web-интерфейс: " + ex.Message); }
    }
    void RefreshPorts()
    {
        var selected = com.Text;
        com.Items.Clear();
        com.Items.AddRange(SerialPort.GetPortNames().OrderBy(s => s).Cast<object>().ToArray());
        com.Text = selected;
    }
    void Info(string message)
    {
        if (IsDisposed) return;
        if (InvokeRequired) { BeginInvoke(() => Info(message)); return; }
        if(log.TextLength>64000)log.Text=log.Text[^32000..];
        log.AppendText($"[{DateTime.Now:HH:mm:ss}] {message}{Environment.NewLine}");
    }
    void SetConnected(bool online)
    {
        if (IsDisposed) return;
        if (InvokeRequired) { BeginInvoke(() => SetConnected(online)); return; }
        connect.Text = online ? "Отключить" : "Подключить";
        state.Text = online ? "Мост подключён" : "Отключено";
        foreach (Control c in new Control[] { host, tcpPort, com, baud, format }) c.Enabled = !online;
    }
    void Disconnect()
    {
        try { current?.Cancel(); } catch { }
        try { activeTcp?.Close(); } catch { }
        try { activeCom?.Close(); } catch { }
    }
    async Task ConnectOrDisconnect()
    {
        if (current != null) { Disconnect(); return; }
        if (string.IsNullOrWhiteSpace(com.Text)) { MessageBox.Show("Укажите виртуальный COM-порт com0com."); return; }
        current = new CancellationTokenSource();
        var token = current.Token;
        try{File.WriteAllLines(prefs,new[]{host.Text.Trim(),tcpPort.Value.ToString(),com.Text.Trim(),baud.Text,format.Text,retry.Checked?"1":"0"});}catch(Exception ex){Info(ex.Message);}
        tx=rx=0;
        do{
        connect.Text="Отменить";state.Text="Подключение…";
        foreach(Control c in new Control[]{host,tcpPort,com,baud,format})c.Enabled=false;
        try
        {
            using var tcp = new TcpClient(); activeTcp = tcp;
            using var timeout=CancellationTokenSource.CreateLinkedTokenSource(token);
            timeout.CancelAfter(6000);
            tcp.NoDelay=true;
            await tcp.ConnectAsync(host.Text.Trim(), (int)tcpPort.Value, timeout.Token);
            var stream = tcp.GetStream();
            var handshake = new byte[11];
            Encoding.ASCII.GetBytes("MBR1").CopyTo(handshake, 0);
            BitConverter.GetBytes(uint.Parse(baud.Text)).CopyTo(handshake, 4);
            Encoding.ASCII.GetBytes(format.Text).CopyTo(handshake, 8);
            await stream.WriteAsync(handshake, timeout.Token);
            var reply = new byte[2];
            await stream.ReadExactlyAsync(reply, timeout.Token);
            if (Encoding.ASCII.GetString(reply) != "OK") throw new IOException("ESP32 отклонил подключение. Проверьте режим трансмиттера и FTDI.");
            var f = format.Text;
            var parity = f[1] == 'E' ? Parity.Even : f[1] == 'O' ? Parity.Odd : Parity.None;
            using var serial = new SerialPort(com.Text.Trim(), int.Parse(baud.Text), parity, f[0] - '0', f[2] == '2' ? StopBits.Two : StopBits.One)
            { ReadTimeout = 500, WriteTimeout = 1000, Handshake = Handshake.None, ReadBufferSize = 8192, WriteBufferSize = 8192 };
            activeCom = serial;
            serial.Open();SetConnected(true);
            Info($"{serial.PortName} ↔ {host.Text}:{tcpPort.Value}; {baud.Text} {format.Text}");
            using var linked = CancellationTokenSource.CreateLinkedTokenSource(token);
            var a = Pump(stream, serial.BaseStream, linked.Token,false);
            var b = Pump(serial.BaseStream, stream, linked.Token,true);
            var first=await Task.WhenAny(a,b);
            linked.Cancel();tcp.Close();serial.Close();
            try{await Task.WhenAll(a,b);}catch(Exception) when(first.IsCompletedSuccessfully||first.IsFaulted||token.IsCancellationRequested){}
            await first;
            Info("Передача завершена");
        }
        catch (OperationCanceledException) { Info(token.IsCancellationRequested?"Соединение остановлено.":"Истёк таймаут подключения."); }
        catch (Exception ex) { Info("Ошибка: " + ex.Message); }
        finally
        {
            activeTcp=null;activeCom=null;
        }
        if(closing||!retry.Checked||token.IsCancellationRequested)break;
        state.Text="Повтор через 3 с";connect.Text="Отменить";
        try{await Task.Delay(3000,token);}catch(OperationCanceledException){break;}
        }while(!closing&&!token.IsCancellationRequested&&retry.Checked);
        current?.Dispose();current=null;if(!closing)SetConnected(false);
    }
    async Task Pump(Stream source, Stream target, CancellationToken cancellationToken,bool outgoing)
    {
        var bytes = new byte[256];
        while (!cancellationToken.IsCancellationRequested)
        {
            int count = await source.ReadAsync(bytes, cancellationToken);
            if (count == 0) break;
            await target.WriteAsync(bytes.AsMemory(0, count), cancellationToken);
            if(outgoing)Interlocked.Add(ref tx,count);else Interlocked.Add(ref rx,count);
        }
    }
}
