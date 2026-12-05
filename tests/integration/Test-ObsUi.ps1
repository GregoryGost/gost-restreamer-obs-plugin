<#
.SYNOPSIS
Проверяет UI одного явно указанного тестового OBS через UI Automation и Win32 API.
.DESCRIPTION
Запускается вспомогательным процессом в интерактивном Windows-сеансе. До действий проверяет PID, путь,
время старта и принадлежность HWND/AutomationElement. Выполняет действия только над этим экземпляром:
показывает/перемещает Dock, проверяет пункт оверлея и его оконную защиту, открывает окно управления
и проверяет навигацию, повторное открытие и минимизацию.
Идентичность загруженной DLL и Qt проверяется по модулям процесса, не по наличию файлов рядом.
Выдаёт JSON результата, а при отказе — ограниченную диагностику собственных окон и throw.
.PARAMETER ObsProcessId
PID собственного запущенного экземпляра; ExpectedExecutable и ExpectedStartTicks защищают от его переиспользования.
.PARAMETER MainWindowHandle
Дескриптор главного OBSBasic того же процесса, полученный запускающим скриптом после подтверждения загрузки.
.PARAMETER WorkspaceRoot
Корень, внутри которого должен находиться реальный исполняемый файл без ссылок.
.PARAMETER ExpectedPluginPath
Точный путь загруженного модуля; ExpectedPluginSHA256 связывает его с выбранной сборкой.
.PARAMETER Launch
Первый запуск показывает и перемещает Dock, второй проверяет уже сохранённые видимость и
ExpectedDockLeft/ExpectedDockTop в физических координатах с допуском два пикселя.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][int] $ObsProcessId,
    [Parameter(Mandatory)][string] $ExpectedExecutable,
    [Parameter(Mandatory)][long] $ExpectedStartTicks,
    [Parameter(Mandatory)][long] $MainWindowHandle,
    [Parameter(Mandatory)][string] $WorkspaceRoot,
    [Parameter(Mandatory)][string] $ExpectedPluginPath,
    [Parameter(Mandatory)][ValidatePattern('^[0-9A-Fa-f]{64}$')][string] $ExpectedPluginSHA256,
    [ValidateSet('ru-RU', 'en-US')][string] $Locale,
    [ValidateRange(1, 2)][int] $Launch = 1,
    [int] $ExpectedDockLeft = 0,
    [int] $ExpectedDockTop = 0,
    [switch] $VerifyBroadcastHotkeys
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type -AssemblyName System.Drawing
$nativeSource = @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public static class ObsWindowInspection {
    [StructLayout(LayoutKind.Sequential)] public struct Rectangle { public int Left; public int Top; public int Right; public int Bottom; }
    [StructLayout(LayoutKind.Sequential)] public struct MonitorInformation { public int Size; public Rectangle Monitor; public Rectangle Work; public uint Flags; }
    public delegate bool WindowVisitor(IntPtr window, IntPtr parameter);
    [DllImport("user32.dll")] public static extern bool EnumWindows(WindowVisitor visitor, IntPtr parameter);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr window, StringBuilder text, int count);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")] public static extern IntPtr GetWindow(IntPtr window, uint command);
    [DllImport("user32.dll", ExactSpelling=true)] public static extern bool PostMessageW(IntPtr window, uint message, IntPtr wParam, IntPtr lParam);
    // Point содержит координаты Windows в пикселях. ScreenToClient переводит их в систему окна.
    [StructLayout(LayoutKind.Sequential)] public struct Point {
        // X и Y представляют горизонталь и вертикаль соответственно.
        public int X;
        public int Y;
    }
    // Преобразует координаты point для адресованного щелчка по дочернему элементу Qt.
    [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr window, ref Point point);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr window, out Rectangle rectangle);
    [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr window, IntPtr insertAfter, int x, int y, int width, int height, uint flags);
    [DllImport("user32.dll")] public static extern IntPtr MonitorFromWindow(IntPtr window, uint flags);
    [DllImport("user32.dll", CharSet=CharSet.Unicode, ExactSpelling=true)] public static extern bool GetMonitorInfoW(IntPtr monitor, ref MonitorInformation information);
    [DllImport("user32.dll")] public static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr window);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr window, IntPtr deviceContext, uint flags);
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr window);
    [DllImport("user32.dll", CharSet=CharSet.Unicode, ExactSpelling=true)] public static extern int GetClassNameW(IntPtr window, StringBuilder name, int count);
    [DllImport("user32.dll")] public static extern bool GetWindowDisplayAffinity(IntPtr window, out uint affinity);
}
'@
Add-Type -TypeDefinition $nativeSource

$workspace = (Resolve-Path -LiteralPath $WorkspaceRoot).Path.TrimEnd('\', '/')
$executable = (Resolve-Path -LiteralPath $ExpectedExecutable).Path
if (-not $executable.StartsWith($workspace + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Исполняемый файл OBS должен находиться внутри рабочего каталога.'
}
$ancestor = Get-Item -LiteralPath $executable
while ($ancestor.FullName -ne $workspace) {
    if (($ancestor.Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw 'Путь тестового OBS не должен проходить через ссылки.'
    }
    $ancestor = if ($ancestor -is [IO.DirectoryInfo]) { $ancestor.Parent } else { $ancestor.Directory }
}

function Assert-OwnedProcess {
    # Проверка PID, исполняемого файла и времени запуска отделяет тестовый OBS от посторонних процессов.
    $owned = [Diagnostics.Process]::GetProcessById($ObsProcessId)
    try {
        if ($owned.HasExited -or $owned.MainModule.FileName -ne $executable -or
            $owned.StartTime.ToUniversalTime().Ticks -ne $ExpectedStartTicks) {
            throw 'Идентичность изолированного процесса OBS изменилась.'
        }
    } finally {
        $owned.Dispose()
    }
}

function Wait-Condition {
    # Ожидает наблюдаемый факт не более пяти секунд, перепроверяя идентичность процесса на каждой итерации.
    # Пауза лишь ограничивает частоту опроса; успех не выводится из истечения времени.
    param([Parameter(Mandatory)][scriptblock] $Condition, [Parameter(Mandatory)][string] $Failure)
    $deadline = [DateTime]::UtcNow.AddSeconds(5)
    do {
        Assert-OwnedProcess
        if (& $Condition) { return }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    try {
        Write-UiDiagnostics $Failure
    } catch {
        [pscustomobject]@{ Check = 'ObsUiDiagnostics'; Failure = $Failure
            DiagnosticError = $_.Exception.Message } | ConvertTo-Json -Compress
    }
    throw $Failure
}

function Assert-OwnedElement {
    # Проверяет PID элемента непосредственно перед его использованием. Поиск по локализованному
    # имени сам по себе не доказывает, что элемент относится к собственной тестовой среде.
    param([Parameter(Mandatory)] $Element)
    Assert-OwnedProcess
    $elementProcessId = $Element.Current.ProcessId
    if ($elementProcessId -ne $ObsProcessId) {
        # diagnostic остаётся в stderr, чтобы конвейеры поиска возвращали только UIA-объекты.
        $diagnostic = [pscustomobject]@{ Check = 'ObsUiOwnership'; ActualPID = $elementProcessId; ExpectedPID = $ObsProcessId
            CallerScriptLineNumber = $MyInvocation.ScriptLineNumber } | ConvertTo-Json -Compress
        [Console]::Error.WriteLine($diagnostic)
        throw 'Элемент интерфейса не принадлежит тестовому процессу OBS.'
    }
}

$russian = $Locale -eq 'ru-RU'
$foregroundBeforeDock = $null
$dockMenuExpandPattern = $null
$dockMenuExpandState = $null
# toolsMenuNames задаёт штатные имена меню OBS с отображаемой мнемоникой и без неё.
$toolsMenuNames = if ($russian) { @('Сервис (T)', 'Сервис') } else { @('Tools') }
$title = if ($russian) { 'GOST Restreamer — Управление и настройки' } else { 'GOST Restreamer — Management and settings' }
# pages задаёт независимый порядок девяти разделов, включая «Чаты».
$pages = if ($russian) {
    @('Потоки', 'Выходы', 'Группы кодирования', 'Профили', 'Заглушки', 'Диагностика', 'Чаты', 'Настройки', 'Расширенные')
} else {
    @('Streams', 'Outputs', 'Encoding groups', 'Profiles', 'Fallback', 'Diagnostics', 'Chats', 'Settings', 'Advanced')
}
$processCondition = [System.Windows.Automation.PropertyCondition]::new(
    [System.Windows.Automation.AutomationElement]::ProcessIdProperty, $ObsProcessId)

Assert-OwnedProcess
$main = [System.Windows.Automation.AutomationElement]::FromHandle([IntPtr]::new($MainWindowHandle))
Assert-OwnedElement $main
if ($main.Current.ClassName -cne 'OBSBasic') { throw 'Переданный дескриптор не относится к главному окну OBS.' }

function Get-ManagementWindows {
    # Окно Qt может быть отдельным корнем или потомком окна-владельца. Объединение поиска с RuntimeId
    # позволяет обнаружить несколько экземпляров без двойного подсчёта одного элемента UIA.
    $roots = @($main) + @([System.Windows.Automation.AutomationElement]::RootElement.FindAll(
        [System.Windows.Automation.TreeScope]::Children, $processCondition))
    $seen = @{}
    foreach ($root in $roots) {
        Assert-OwnedElement $root
        $candidates = @($root) + @($root.FindAll([System.Windows.Automation.TreeScope]::Descendants, $processCondition))
        foreach ($candidate in $candidates) {
            # Свойства размонтируемых элементов могут временно смениться сразу после закрытия меню.
            if ($candidate.Current.ProcessId -eq $ObsProcessId -and
                $candidate.Current.Name.StartsWith('GOST Restreamer — ', [StringComparison]::Ordinal)) {
                Assert-OwnedElement $candidate
                $identity = $candidate.GetRuntimeId() -join ':'
                if (-not $seen.ContainsKey($identity)) {
                    $seen[$identity] = $true
                    Write-Output $candidate
                }
            }
        }
    }
}

function Get-VisibleManagementWindows {
    @(Get-ManagementWindows | Where-Object { -not $_.Current.IsOffscreen })
}

function Write-UiDiagnostics {
    # Диагностика ограничена тем же PID и небольшим набором дочерних элементов. Ошибка диагностики
    # не подменяет исходный отказ Wait-Condition; основной сценарий всё равно считается неуспешным.
    param([string] $Failure)
    Assert-OwnedProcess
    $nativeWindows = [Collections.Generic.List[object]]::new()
    $visitor = [ObsWindowInspection+WindowVisitor] {
        param([IntPtr] $window, [IntPtr] $parameter)
        $ownerProcess = [uint32]0
        $null = [ObsWindowInspection]::GetWindowThreadProcessId($window, [ref]$ownerProcess)
        if ($ownerProcess -eq $ObsProcessId) {
            $text = [Text.StringBuilder]::new(1024)
            $null = [ObsWindowInspection]::GetWindowText($window, $text, $text.Capacity)
            $nativeWindows.Add([pscustomobject]@{
                Handle = $window.ToInt64(); Title = $text.ToString()
                Visible = [ObsWindowInspection]::IsWindowVisible($window)
                Owner = [ObsWindowInspection]::GetWindow($window, 4).ToInt64()
            })
        }
        return $true
    }
    $null = [ObsWindowInspection]::EnumWindows($visitor, [IntPtr]::Zero)
    $roots = @([System.Windows.Automation.AutomationElement]::RootElement.FindAll(
        [System.Windows.Automation.TreeScope]::Children, $processCondition))
    $rootDetails = @($roots | ForEach-Object {
        Assert-OwnedElement $_
        [pscustomobject]@{ Name = $_.Current.Name; Offscreen = $_.Current.IsOffscreen
            Handle = $_.Current.NativeWindowHandle; Class = $_.Current.ClassName }
    })
    $descendants = @()
    foreach ($root in @($main) + @($roots | Where-Object { $_.Current.Name -ceq 'GOST Restreamer' })) {
        Assert-OwnedElement $root
        $descendants += @($root.FindAll([System.Windows.Automation.TreeScope]::Descendants,
            $processCondition) | Where-Object {
                Assert-OwnedElement $_
                $_.Current.NativeWindowHandle -ne 0 -or $_.Current.Name.StartsWith('GOST Restreamer', [StringComparison]::Ordinal)
            } | Select-Object -First 50 | ForEach-Object {
                [pscustomobject]@{ Name = $_.Current.Name; Offscreen = $_.Current.IsOffscreen
                    Handle = $_.Current.NativeWindowHandle; Class = $_.Current.ClassName }
            })
    }
    $currentDockMenuState = $null
    if ($dockMenuExpandPattern) {
        try { $currentDockMenuState = $dockMenuExpandPattern.Current.ExpandCollapseState.ToString() } catch { $currentDockMenuState = 'Unavailable' }
    }
    [pscustomobject]@{ Check = 'ObsUiDiagnostics'; Failure = $Failure; ProcessId = $ObsProcessId
        MainHandle = $MainWindowHandle; NativeWindows = $nativeWindows.ToArray(); UiaRoots = $rootDetails
        UiaDescendants = $descendants; ForegroundBeforeDock = $foregroundBeforeDock
        ForegroundIsMain = ([ObsWindowInspection]::GetForegroundWindow().ToInt64() -eq $MainWindowHandle)
        DockMenuExpandState = $currentDockMenuState } | ConvertTo-Json -Depth 5 -Compress
}

# Открывает только штатное меню «Сервис» собственного главного окна и вызывает единственный пункт плагина.
# Перед каждым открытием подтверждает foreground; результат активации ManagementWindow наблюдается отдельно.
function Invoke-ToolsMenuManagement {
    Assert-OwnedElement $main
    $main.SetFocus()
    # foreground фиксирует подтверждение собственного главного окна до любого действия над меню.
    $foreground = Prepare-OwnedMainForeground
    if (-not $foreground.Verified) {
        throw 'Не подтверждено foreground-предусловие собственного меню Сервис.'
    }
    # menuCondition ограничивает оба этапа поиска пунктами меню, исключая Dock и другие элементы с тем же названием.
    $menuCondition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::MenuItem)
    # toolsMenus содержит только видимое штатное меню собственного главного окна.
    $toolsMenus = @($main.FindAll([System.Windows.Automation.TreeScope]::Descendants, $menuCondition) |
        Where-Object { $_.Current.Name -cin $toolsMenuNames -and -not $_.Current.IsOffscreen })
    if ($toolsMenus.Count -ne 1) { throw 'Не найдено единственное штатное меню Сервис.' }
    Assert-OwnedElement $toolsMenus[0]
    # expand открывает подтверждённое меню по UIA без глобальных клавиш или координатных щелчков.
    $expand = $toolsMenus[0].GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern)
    $expand.Expand()
    # actionCondition ищет пункт плагина исключительно внутри открытого меню «Сервис».
    $actionCondition = [System.Windows.Automation.AndCondition]::new($menuCondition,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::NameProperty, 'GOST Restreamer'))
    Wait-Condition {
        Assert-OwnedElement $toolsMenus[0]
        @($toolsMenus[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $actionCondition)).Count -eq 1
    } 'В меню Сервис не появился единственный пункт GOST Restreamer.'
    # actions содержит проверенный единственный пункт; повторный поиск исключает сохранение устаревшего элемента.
    $actions = @($toolsMenus[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $actionCondition))
    if ($actions.Count -ne 1) { throw 'Состав пунктов GOST Restreamer в меню Сервис изменился.' }
    Assert-OwnedElement $actions[0]
    if ($actions[0].Current.IsOffscreen -or -not $actions[0].Current.IsEnabled) {
        throw 'Пункт GOST Restreamer в меню Сервис недоступен пользователю.'
    }
    $actions[0].GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
    return $foreground
}

function Assert-OwnedDock {
    param([Parameter(Mandatory)][IntPtr] $Window)
    Assert-OwnedProcess
    $ownerProcess = [uint32]0
    $null = [ObsWindowInspection]::GetWindowThreadProcessId($Window, [ref]$ownerProcess)
    $nativeTitle = [Text.StringBuilder]::new(1024)
    if ($ownerProcess -eq $ObsProcessId) {
        $null = [ObsWindowInspection]::GetWindowText($Window, $nativeTitle, $nativeTitle.Capacity)
    }
    if ($Window -eq [IntPtr]::Zero -or $ownerProcess -ne $ObsProcessId -or
        $nativeTitle.ToString() -cne 'GOST Restreamer' -or
        [ObsWindowInspection]::GetWindow($Window, 4).ToInt64() -ne $MainWindowHandle -or
        -not [ObsWindowInspection]::IsWindowVisible($Window)) {
        throw 'Не подтверждён собственный видимый плавающий Dock.'
    }
}

function Get-OwnedDock {
    # Требует один видимый плавающий Dock с владельцем MainWindowHandle и точным названием.
    # После перечисления ещё раз проверяем принадлежность и состояние окна через Win32.
    # Вызывающий код также проверяет окно перед действием; один сохранённый HWND не подтверждает его пригодность.
    Assert-OwnedProcess
    $handles = [Collections.Generic.List[long]]::new()
    $visitor = [ObsWindowInspection+WindowVisitor] {
        param([IntPtr] $window, [IntPtr] $parameter)
        $ownerProcess = [uint32]0
        $null = [ObsWindowInspection]::GetWindowThreadProcessId($window, [ref]$ownerProcess)
        if ($ownerProcess -eq $ObsProcessId -and [ObsWindowInspection]::IsWindowVisible($window)) {
            $nativeTitle = [Text.StringBuilder]::new(1024)
            $null = [ObsWindowInspection]::GetWindowText($window, $nativeTitle, $nativeTitle.Capacity)
            if ($nativeTitle.ToString() -ceq 'GOST Restreamer' -and
                [ObsWindowInspection]::GetWindow($window, 4).ToInt64() -eq $MainWindowHandle) {
                $handles.Add($window.ToInt64())
            }
        }
        return $true
    }
    $null = [ObsWindowInspection]::EnumWindows($visitor, [IntPtr]::Zero)
    if ($handles.Count -ne 1) { throw 'Не найден единственный собственный плавающий Dock.' }
    $window = [IntPtr]::new($handles[0])
    Assert-OwnedDock $window
    return $window
}

function Read-DockPosition {
    param([Parameter(Mandatory)][IntPtr] $Window)
    Assert-OwnedDock $Window
    # Геометрия сравнивается в физических координатах; прежний контекст DPI восстанавливается в finally.
    $previousDpi = [ObsWindowInspection]::SetThreadDpiAwarenessContext([IntPtr]::new(-4))
    if ($previousDpi -eq [IntPtr]::Zero) { throw 'Не удалось установить контекст физических координат тестового потока.' }
    try {
        $rectangle = [ObsWindowInspection+Rectangle]::new()
        if (-not [ObsWindowInspection]::GetWindowRect($Window, [ref]$rectangle)) { throw 'Не удалось прочитать положение Dock.' }
        return [pscustomobject]@{ Left = $rectangle.Left; Top = $rectangle.Top
            Width = $rectangle.Right - $rectangle.Left; Height = $rectangle.Bottom - $rectangle.Top }
    } finally {
        $null = [ObsWindowInspection]::SetThreadDpiAwarenessContext($previousDpi)
    }
}

function Move-OwnedDock {
    # Выбирает отличимое положение внутри рабочей области текущего монитора с запасом 64 пикселя.
    # Размер/порядок окон не меняются; недостаточная область — отказ тестовой среды, а не перемещение вслепую.
    param([Parameter(Mandatory)][IntPtr] $Window)
    Assert-OwnedDock $Window
    $previousDpi = [ObsWindowInspection]::SetThreadDpiAwarenessContext([IntPtr]::new(-4))
    if ($previousDpi -eq [IntPtr]::Zero) { throw 'Не удалось установить контекст физических координат тестового потока.' }
    try {
        $rectangle = [ObsWindowInspection+Rectangle]::new()
        if (-not [ObsWindowInspection]::GetWindowRect($Window, [ref]$rectangle)) { throw 'Не удалось прочитать исходную геометрию Dock.' }
        $information = [ObsWindowInspection+MonitorInformation]::new()
        $information.Size = [Runtime.InteropServices.Marshal]::SizeOf([type][ObsWindowInspection+MonitorInformation])
        $monitor = [ObsWindowInspection]::MonitorFromWindow($Window, 2)
        if ($monitor -eq [IntPtr]::Zero -or -not [ObsWindowInspection]::GetMonitorInfoW($monitor, [ref]$information)) {
            throw 'Не удалось определить рабочую область монитора Dock.'
        }
        $width = $rectangle.Right - $rectangle.Left
        $height = $rectangle.Bottom - $rectangle.Top
        if ($information.Work.Right - $information.Work.Left -lt $width + 128 -or
            $information.Work.Bottom - $information.Work.Top -lt $height + 128) {
            throw 'Рабочая область недостаточна для безопасной проверки перемещения Dock.'
        }
        $targetLeft = $information.Work.Left + 64
        $targetTop = $information.Work.Top + 64
        if ([Math]::Abs($targetLeft - $rectangle.Left) -lt 32 -and [Math]::Abs($targetTop - $rectangle.Top) -lt 32) {
            $targetLeft = $information.Work.Right - $width - 64
            $targetTop = $information.Work.Bottom - $height - 64
        }
        if ([Math]::Abs($targetLeft - $rectangle.Left) -lt 32 -and [Math]::Abs($targetTop - $rectangle.Top) -lt 32) {
            throw 'Не найдено отличимое безопасное положение Dock.'
        }
        Assert-OwnedDock $Window
        if (-not [ObsWindowInspection]::SetWindowPos($Window, [IntPtr]::Zero, $targetLeft, $targetTop, 0, 0, 0x15)) {
            throw 'Не удалось переместить собственный Dock.'
        }
        Wait-Condition {
            $current = Read-DockPosition $Window
            [Math]::Abs($current.Left - $targetLeft) -le 2 -and [Math]::Abs($current.Top - $targetTop) -le 2
        } 'Собственный Dock не достиг проверяемого положения.'
        return Read-DockPosition $Window
    } finally {
        $null = [ObsWindowInspection]::SetThreadDpiAwarenessContext($previousDpi)
    }
}

function Assert-DockObservations {
    # Проверяет единственный видимый рабочий селектор Stream и наблюдаемую остановку OBS в пустом Isolated.
    # Пустой сервер оставляет выбор выключенным; проверяется доступность через UIA, а не возможность выбора.
    Assert-OwnedDock $dockWindow
    # dockElement ограничивает поиск подтверждённым собственным HWND Dock.
    $dockElement = [System.Windows.Automation.AutomationElement]::FromHandle($dockWindow)
    Assert-OwnedElement $dockElement
    # labelsCondition выбирает подписи только того же процесса; selectorCondition — только QComboBox этого Dock.
    $labelsCondition = [System.Windows.Automation.AndCondition]::new($processCondition,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::ClassNameProperty, 'QLabel'))
    $selectorCondition = [System.Windows.Automation.AndCondition]::new($processCondition,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::ClassNameProperty, 'QComboBox'))
    # expectedStream совпадает с доступным именем Settings.Stream; expectedIdle задаёт локальный статус OBS.
    $expectedStream = if ($russian) { 'Поток для текущего профиля OBS' } else { 'Stream for the current OBS profile' }
    $expectedIdle = if ($russian) { 'Трансляция остановлена' } else { 'Streaming stopped' }
    # expectedConnection задаёт верхний регистр отсутствующего наблюдения сервера в чистой конфигурации.
    $expectedConnection = if ($russian) { 'НЕТ ДАННЫХ' } else { 'NO DATA' }
    # settingsCondition обнаруживает прежнюю кнопку по имени и objectName только внутри подтверждённого Dock.
    $settingsCondition = [System.Windows.Automation.AndCondition]::new($processCondition,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::ControlTypeProperty,
            [System.Windows.Automation.ControlType]::Button))
    # settingsButtons перебирает реальные кнопки Dock, исключая совпадения в меню или другом окне.
    $settingsButtons = @($dockElement.FindAll([System.Windows.Automation.TreeScope]::Descendants, $settingsCondition) |
        Where-Object {
            Assert-OwnedElement $_
            $_.Current.AutomationId -ceq 'managementButton' -or
                $_.Current.Name -cin @('Открыть управление и настройки', 'Open management and settings')
        })
    if ($settingsButtons.Count -ne 0) { throw 'В Dock осталась кнопка управления и настроек.' }
    # Условие ожидания повторно проверяет владение найденными элементами и их фактические свойства.
    Wait-Condition {
        Assert-OwnedDock $dockWindow
        Assert-OwnedElement $dockElement
        # selectors содержит только видимые ComboBox с правильным локализованным именем и типом UIA.
        $selectors = @($dockElement.FindAll([System.Windows.Automation.TreeScope]::Descendants, $selectorCondition) |
            ForEach-Object {
                Assert-OwnedElement $_
                if (-not $_.Current.IsOffscreen -and $_.Current.Name -ceq $expectedStream -and
                    $_.Current.ControlType -eq [System.Windows.Automation.ControlType]::ComboBox) { $_ }
            })
        # names содержит реальные подписи того же Dock; блок обработки проверяет принадлежность каждой.
        $names = @($dockElement.FindAll([System.Windows.Automation.TreeScope]::Descendants, $labelsCondition) |
            ForEach-Object { Assert-OwnedElement $_; $_.Current.Name })
        $selectors.Count -eq 1 -and @($names | Where-Object { $_ -ceq $expectedIdle }).Count -eq 1 -and
            @($names | Where-Object { $_ -ceq $expectedConnection }).Count -eq 1
    } 'Dock не показывает селектор Stream, остановку OBS и состояние подключения в верхнем регистре.'
}

function Save-OwnedDockImage {
    # PrintWindow снимает только подтверждённое окно Dock, не содержимое чужих окон рабочего стола.
    # Файл остаётся рядом с результатами собственной portable-копии; DPI записывается как измеренный факт.
    Assert-OwnedDock $dockWindow
    $position = Read-DockPosition $dockWindow
    if ($position.Width -le 0 -or $position.Height -le 0 -or
        $position.Width -gt 8192 -or $position.Height -gt 8192) {
        throw 'Недопустимый размер собственного Dock для снимка.'
    }
    $fixtureRoot = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $executable))
    $resultRoot = (Resolve-Path -LiteralPath (Join-Path $fixtureRoot 'config/obs-studio/test-results')).Path
    if (-not $resultRoot.StartsWith($workspace + [IO.Path]::DirectorySeparatorChar,
            [StringComparison]::OrdinalIgnoreCase)) { throw 'Каталог снимка должен находиться в workspace.' }
    $imagePath = Join-Path $resultRoot "launch-$Launch-dock.png"
    $bitmap = [Drawing.Bitmap]::new($position.Width, $position.Height)
    try {
        $graphics = [Drawing.Graphics]::FromImage($bitmap)
        try {
            $context = $graphics.GetHdc()
            try {
                Assert-OwnedDock $dockWindow
                if (-not [ObsWindowInspection]::PrintWindow($dockWindow, $context, 2)) {
                    throw 'Не удалось получить снимок собственного Dock.'
                }
            } finally { $graphics.ReleaseHdc($context) }
        } finally { $graphics.Dispose() }
        $bitmap.Save($imagePath, [Drawing.Imaging.ImageFormat]::Png)
    } finally { $bitmap.Dispose() }
    $imageHasher = [Security.Cryptography.SHA256]::Create()
    try {
        $imageStream = [IO.File]::OpenRead($imagePath)
        try {
            $imageHash = [BitConverter]::ToString($imageHasher.ComputeHash($imageStream)).Replace('-', '')
        } finally { $imageStream.Dispose() }
    } finally { $imageHasher.Dispose() }
    return [pscustomobject]@{ Path = $imagePath; SHA256 = $imageHash
        Width = $position.Width; Height = $position.Height; Dpi = [ObsWindowInspection]::GetDpiForWindow($dockWindow) }
}

function Observe-ManagementActivation {
    # Только наблюдает активное окно после действия плагина. Принудительный SetForegroundWindow здесь
    # сделал бы проверку активации самоподтверждающейся; подготовка исходного окна выполняется отдельно.
    $deadline = [DateTime]::UtcNow.AddSeconds(1)
    do {
        Assert-OwnedElement $management
        if ([ObsWindowInspection]::GetForegroundWindow().ToInt64() -eq $management.Current.NativeWindowHandle) { return $true }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $deadline)
    return $false
}

# Подготавливает собственное главное окно к UI-действиям и отдельно подтверждает foreground.
# ObservationSeconds ограничивает ожидание фактической активации; успех SetFocus/SetForegroundWindow сам по себе недостаточен.
function Prepare-OwnedMainForeground {
    param([ValidateRange(1, 20)][int] $ObservationSeconds = 1)
    # Подготовка исходного активного окна проверяется отдельно от результата активации окна управления.
    Assert-OwnedElement $main
    # window — зафиксированный HWND собственного OBS; ownerProcess проверяет его текущий PID.
    $window = [IntPtr]::new($MainWindowHandle)
    $ownerProcess = [uint32]0
    $null = [ObsWindowInspection]::GetWindowThreadProcessId($window, [ref]$ownerProcess)
    # nativeTitle содержит заголовок именно этого HWND для проверки штатного главного окна.
    $nativeTitle = [Text.StringBuilder]::new(1024)
    if ($ownerProcess -eq $ObsProcessId) { $null = [ObsWindowInspection]::GetWindowText($window, $nativeTitle, $nativeTitle.Capacity) }
    if ($ownerProcess -ne $ObsProcessId -or $main.Current.ClassName -cne 'OBSBasic' -or
        $main.Current.NativeWindowHandle -ne $MainWindowHandle -or
        -not $nativeTitle.ToString().StartsWith('OBS 33.0.3 - ', [StringComparison]::Ordinal)) {
        throw 'Не подтверждено собственное главное окно для подготовки проверки активации.'
    }
    Assert-OwnedProcess
    # UIA сначала запрашивает фокус своего главного окна; затем проверяется реальный foreground Win32.
    $main.SetFocus()
    # requested — результат запроса Win32, который сохраняется отдельно от наблюдаемого подтверждения.
    $requested = [ObsWindowInspection]::SetForegroundWindow($window)
    # deadline — конечное время ожидания фактической активации, без действий над чужими окнами.
    $deadline = [DateTime]::UtcNow.AddSeconds($ObservationSeconds)
    do {
        Assert-OwnedProcess
        if ([ObsWindowInspection]::GetForegroundWindow() -eq $window) {
            return [pscustomobject]@{ Requested = $requested; Verified = $true }
        }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $deadline)
    return [pscustomobject]@{ Requested = $requested; Verified = $false }
}

function Get-VisibleOwnedChatOverlays {
    # Отбирает только видимый нативный оверлей подтверждённого OBS по имени его класса.
    Assert-OwnedProcess
    # overlays содержит HWND собственного экземпляра. visitor добавляет подходящие окна без действий над ними.
    $overlays = [Collections.Generic.List[long]]::new()
    $visitor = [ObsWindowInspection+WindowVisitor] {
        param([IntPtr] $window, [IntPtr] $parameter)
        # owner отличает принадлежащее тесту окно от оверлеев других процессов.
        $owner = [uint32]0
        $null = [ObsWindowInspection]::GetWindowThreadProcessId($window, [ref]$owner)
        if ($owner -eq $ObsProcessId -and [ObsWindowInspection]::IsWindowVisible($window)) {
            # className содержит точное Win32-имя окна независимо от локали OBS.
            $className = [Text.StringBuilder]::new(256)
            $null = [ObsWindowInspection]::GetClassNameW($window, $className, $className.Capacity)
            if ($className.ToString() -ceq 'GOSTRestreamerChatOverlay') { $overlays.Add($window.ToInt64()) }
        }
        return $true
    }
    $null = [ObsWindowInspection]::EnumWindows($visitor, [IntPtr]::Zero)
    $overlays.ToArray()
}

function Test-OwnedChatOverlayMenu {
    # Проверяет показ и скрытие независимого оверлея при закрытом окне управления. Main должен быть в foreground.
    # initialForeground подтверждает принадлежность и готовность главного окна до действий меню.
    $initialForeground = Prepare-OwnedMainForeground -ObservationSeconds 20
    if (-not $initialForeground.Verified) { throw 'Не удалось подготовить собственное меню оверлея.' }
    if ([ObsWindowInspection]::GetDpiForWindow([IntPtr]::new($MainWindowHandle)) -ne 96) {
        throw 'Для проверки оверлея требуется масштаб Windows 100 %.'
    }
    if (@(Get-VisibleOwnedChatOverlays).Count -ne 0) { throw 'Оверлей виден сразу после запуска.' }
    # menuNames и overlayName задают штатный пункт OBS и локализованное действие плагина.
    $menuNames = if ($russian) { @('Док-панели (D)', 'Док-панели') } else { @('Docks') }
    $overlayName = if ($russian) { 'Оверлей чата' } else { 'Chat overlay' }
    # menuItem ограничивает поиск UIA пунктами меню. overlayItem дополнительно проверяет имя.
    $menuItem = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::MenuItem)
    $overlayItem = [System.Windows.Automation.AndCondition]::new($menuItem,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::NameProperty, $overlayName))
    # menus содержит единственное верхнее меню «Док-панели» собственного OBS.
    $menus = @($main.FindAll([System.Windows.Automation.TreeScope]::Descendants, $menuItem) |
        Where-Object { $_.Current.Name -cin $menuNames })
    if ($menus.Count -ne 1) { throw 'Не подтверждено штатное меню «Док-панели».' }
    Assert-OwnedElement $menus[0]
    # expand представляет раскрытие штатного меню, invoke на его действии зависит от открытия меню.
    $expand = $menus[0].GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern)
    # visible задаёт ожидаемую видимость сначала после показа, затем после скрытия.
    foreach ($visible in @($true, $false)) {
        Assert-OwnedElement $menus[0]
        $expand.Expand()
        Wait-Condition {
            @($menus[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $overlayItem)).Count -eq 1
        } 'Пункт «Оверлей чата» отсутствует в штатном меню.'
        # overlayAction принадлежит верхнему меню и адресуется только по подтверждённому UIA PID.
        $overlayAction = @($menus[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $overlayItem))[0]
        Assert-OwnedElement $overlayAction
        $overlayAction.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
        Wait-Condition { @(Get-VisibleOwnedChatOverlays).Count -eq [int]$visible } 'Видимость оверлея не изменилась.'
        if ($visible) {
            # overlay связывает свойства защиты и масштаба с точным видимым окном теста.
            $overlay = [IntPtr]::new([long](@(Get-VisibleOwnedChatOverlays)[0]))
            # owner повторно подтверждает PID перед чтением свойств. affinity получает флаг защиты окна.
            $owner = [uint32]0
            $affinity = [uint32]0
            $null = [ObsWindowInspection]::GetWindowThreadProcessId($overlay, [ref]$owner)
            if ($owner -ne $ObsProcessId -or [ObsWindowInspection]::GetDpiForWindow($overlay) -ne 96 -or
                -not [ObsWindowInspection]::GetWindowDisplayAffinity($overlay, [ref]$affinity) -or $affinity -ne 0x11) {
                throw 'Свойства видимого оверлея не подтверждают WDA_EXCLUDEFROMCAPTURE при масштабе 100 %.'
            }
            if ([ObsWindowInspection]::GetForegroundWindow() -eq $overlay) { throw 'Оверлей перехватил фокус.' }
        }
    }
    return [pscustomobject]@{ ShowHideVerified = $true; Affinity = $affinity; Dpi = 96 }
}

$foregroundBeforeDock = Prepare-OwnedMainForeground -ObservationSeconds 20
if (-not $foregroundBeforeDock.Verified) {
    try { Write-UiDiagnostics 'Не подтверждено foreground-предусловие собственного меню Dock.' } catch { }
    throw 'Не подтверждено foreground-предусловие fixture; действия меню не выполнялись.'
}
if ($Launch -eq 1) {
    $menuNames = if ($russian) { @('Док-панели (D)', 'Док-панели') } else { @('Docks') }
    $menuCondition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::MenuItem)
    $docksMenus = @($main.FindAll([System.Windows.Automation.TreeScope]::Descendants, $menuCondition) |
        Where-Object { $_.Current.Name -cin $menuNames })
    if ($docksMenus.Count -ne 1) {
        try { Write-UiDiagnostics 'Не найдено единственное штатное меню Dock.' } catch { }
        throw 'Не найдено единственное штатное меню Dock.'
    }
    Assert-OwnedElement $docksMenus[0]
    $expand = $docksMenus[0].GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern)
    $dockMenuExpandPattern = $expand
    $expand.Expand()
    $dockMenuExpandState = $expand.Current.ExpandCollapseState.ToString()
    $dockActionCondition = [System.Windows.Automation.AndCondition]::new($menuCondition,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::NameProperty, 'GOST Restreamer'))
    Wait-Condition {
        @($docksMenus[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $dockActionCondition)).Count -eq 1
    } 'В меню Dock не появился пункт GOST Restreamer.'
    $dockAction = @($docksMenus[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $dockActionCondition))[0]
    Assert-OwnedElement $dockAction
    $dockAction.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
}
# Ожидание проверяет собственный видимый Dock по HWND и владельцу, независимо от удалённой кнопки настроек.
Wait-Condition {
    try { $null = Get-OwnedDock; return $true } catch { return $false }
} 'Собственный видимый Dock не появился или не восстановился.'
$dockWindow = Get-OwnedDock
if ($Launch -eq 1) {
    $dockPosition = Move-OwnedDock $dockWindow
} else {
    $dockPosition = Read-DockPosition $dockWindow
    if ([Math]::Abs($dockPosition.Left - $ExpectedDockLeft) -gt 2 -or
        [Math]::Abs($dockPosition.Top - $ExpectedDockTop) -gt 2) {
        throw 'Повторный запуск не восстановил сохранённое положение Dock.'
    }
}
Assert-DockObservations
$dockScreenshot = Save-OwnedDockImage
if (@(Get-ManagementWindows).Count -ne 0) { throw 'Расширенное окно создано до выбора пункта меню Сервис.' }
# chatOverlay фиксирует нативные свойства при показе и скрытии до открытия окна управления.
$chatOverlay = Test-OwnedChatOverlayMenu
# foregroundBeforeInitialToolsMenu сохраняет проверенное предусловие первого открытия из меню.
$foregroundBeforeInitialToolsMenu = Invoke-ToolsMenuManagement
Wait-Condition { @(Get-VisibleManagementWindows).Count -eq 1 } 'Расширенное окно не открылось.'
$management = @(Get-VisibleManagementWindows)[0]
Assert-OwnedElement $management
if ($management.Current.Name -cne $title) { throw 'Заголовок расширенного окна не соответствует локализации.' }
$managementHandle = $management.Current.NativeWindowHandle
$runtimeId = $management.GetRuntimeId() -join ':'
if ($managementHandle -eq 0) { throw 'Не подтверждён собственный дескриптор расширенного окна.' }

function Assert-SameManagementWindow {
    # При повторном выборе пункта меню или восстановлении сравниваются HWND и UIA RuntimeId. После скрытия и показа Qt
    # вправе пересоздать нативный дескриптор: тот сценарий ниже проверяет единственность и сохранение раздела.
    # Stage называет повторное действие, для которого сравниваются идентичности окна.
    param([Parameter(Mandatory)][string] $Stage)
    # windows содержит все видимые экземпляры управления того же процесса без повторного учёта UIA.
    $windows = @(Get-VisibleManagementWindows)
    if ($windows.Count -ne 1 -or $windows[0].Current.NativeWindowHandle -ne $managementHandle -or
        ($windows[0].GetRuntimeId() -join ':') -ne $runtimeId) {
        # actual сохраняет идентичности обнаруженных окон для диагностики исходного несоответствия.
        $actual = @($windows | ForEach-Object {
            Assert-OwnedElement $_
            [pscustomobject]@{ Handle = $_.Current.NativeWindowHandle; RuntimeId = ($_.GetRuntimeId() -join ':')
                Title = $_.Current.Name; Offscreen = $_.Current.IsOffscreen }
        })
        [pscustomobject]@{ Check = 'ObsUiIdentity'; Stage = $Stage; ExpectedHandle = $managementHandle
            ExpectedRuntimeId = $runtimeId; ActualCount = $windows.Count; Actual = $actual } |
            ConvertTo-Json -Depth 4 -Compress
        try { Write-UiDiagnostics ('Идентичность окна: ' + $Stage) } catch { }
        throw ('Повторное открытие не сохранило единственный экземпляр расширенного окна: ' + $Stage)
    }
    Assert-OwnedElement $windows[0]
}

function Close-OwnedManagementWindow {
    # WM_CLOSE адресуется только повторно подтверждённому собственному окну. Это пользовательское
    # закрытие, которое должно скрыть ManagementWindow, а не остановить OBS или общий Runtime.
    Assert-OwnedElement $management
    $window = [IntPtr]::new($management.Current.NativeWindowHandle)
    $ownerProcess = [uint32]0
    $null = [ObsWindowInspection]::GetWindowThreadProcessId($window, [ref]$ownerProcess)
    $nativeTitle = [Text.StringBuilder]::new(1024)
    $null = [ObsWindowInspection]::GetWindowText($window, $nativeTitle, $nativeTitle.Capacity)
    if ($window -eq [IntPtr]::Zero -or $ownerProcess -ne $ObsProcessId -or
        $management.Current.Name -cne $title -or $nativeTitle.ToString() -cne $title) {
        throw 'Не подтверждена идентичность закрываемого расширенного окна.'
    }
    Assert-OwnedProcess
    if (-not [ObsWindowInspection]::PostMessageW($window, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)) {
        throw 'Не удалось запросить штатное закрытие расширенного окна.'
    }
}

function Get-VisibleNativeManagementHandles {
    Assert-OwnedProcess
    $handles = [Collections.Generic.List[long]]::new()
    $visitor = [ObsWindowInspection+WindowVisitor] {
        param([IntPtr] $window, [IntPtr] $parameter)
        $ownerProcess = [uint32]0
        $null = [ObsWindowInspection]::GetWindowThreadProcessId($window, [ref]$ownerProcess)
        if ($ownerProcess -eq $ObsProcessId -and [ObsWindowInspection]::IsWindowVisible($window)) {
            $nativeTitle = [Text.StringBuilder]::new(1024)
            $null = [ObsWindowInspection]::GetWindowText($window, $nativeTitle, $nativeTitle.Capacity)
            if ($nativeTitle.ToString() -ceq $title) { $handles.Add($window.ToInt64()) }
        }
        return $true
    }
    $null = [ObsWindowInspection]::EnumWindows($visitor, [IntPtr]::Zero)
    $handles.ToArray()
}

$navigationCondition = [System.Windows.Automation.PropertyCondition]::new(
    [System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::ListItem)
$navigation = @($management.FindAll([System.Windows.Automation.TreeScope]::Descendants, $navigationCondition))
$names = @($navigation | ForEach-Object { $_.Current.Name })
if ($names.Count -ne $pages.Count -or ($names -join '|') -cne ($pages -join '|')) {
    throw 'Не подтверждены локализованные разделы расширенного окна.'
}
# foregroundBeforeToolsMenu фиксирует подготовку главного окна отдельно от наблюдения активации управления.
$foregroundBeforeToolsMenu = Invoke-ToolsMenuManagement
Assert-SameManagementWindow 'secondToolsMenu'
# activationAfterToolsMenu наблюдает результат действия плагина без принудительного фокуса окна управления.
$activationAfterToolsMenu = Observe-ManagementActivation
$windowPattern = $management.GetCurrentPattern([System.Windows.Automation.WindowPattern]::Pattern)
$minimizeVerified = $false
$activationAfterRestore = $null
$foregroundBeforeRestore = $null
if ($windowPattern.Current.CanMinimize) {
    Assert-OwnedElement $management
    $windowPattern.SetWindowVisualState([System.Windows.Automation.WindowVisualState]::Minimized)
    Wait-Condition { $windowPattern.Current.WindowVisualState -eq [System.Windows.Automation.WindowVisualState]::Minimized } 'Окно не свернулось.'
    $foregroundBeforeRestore = Invoke-ToolsMenuManagement
    Wait-Condition { $windowPattern.Current.WindowVisualState -eq [System.Windows.Automation.WindowVisualState]::Normal } 'Пункт меню Сервис не восстановил свёрнутое окно.'
    Assert-SameManagementWindow 'minimizeRestore'
    $activationAfterRestore = Observe-ManagementActivation
    $minimizeVerified = $true
}
Assert-OwnedElement $management
$selectedSection = $navigation[$navigation.Count - 1]
Assert-OwnedElement $selectedSection
$selection = $selectedSection.GetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern)
$selection.Select()
Wait-Condition { $selection.Current.IsSelected } 'Не удалось выбрать последний раздел перед закрытием.'
Close-OwnedManagementWindow
Wait-Condition { @(Get-VisibleManagementWindows).Count -eq 0 } 'Закрытие не скрыло расширенное окно.'
Assert-OwnedElement $main
# foregroundBeforeReopen подтверждает, что после скрытия пункт штатного меню остаётся доступен.
$foregroundBeforeReopen = Invoke-ToolsMenuManagement
Wait-Condition { @(Get-VisibleManagementWindows).Count -eq 1 } 'Повторное открытие скрытого окна не завершилось.'
$reopened = @(Get-VisibleManagementWindows)[0]
Assert-OwnedElement $reopened
if ($reopened.Current.Name -cne $title) { throw 'Повторно открытое окно имеет неверный локализованный заголовок.' }
$reopenedNavigation = @($reopened.FindAll([System.Windows.Automation.TreeScope]::Descendants, $navigationCondition))
$reopenedNames = @($reopenedNavigation | ForEach-Object { $_.Current.Name })
if ($reopenedNames.Count -ne $pages.Count -or ($reopenedNames -join '|') -cne ($pages -join '|')) {
    throw 'Повторно открытое окно потеряло локализованные разделы.'
}
$reopenedSection = $reopenedNavigation[$reopenedNavigation.Count - 1]
Assert-OwnedElement $reopenedSection
$reopenedSelection = $reopenedSection.GetCurrentPattern([System.Windows.Automation.SelectionItemPattern]::Pattern)
Wait-Condition { $reopenedSelection.Current.IsSelected } 'Закрытие и повторное открытие сбросили выбранный раздел.'
# Qt может пересоздать нативный дескриптор скрытого окна; после открытия подтверждается единственность видимого окна.
$reopenedHandle = $reopened.Current.NativeWindowHandle
if ($reopenedHandle -eq 0) { throw 'Не подтверждён дескриптор повторно открытого окна.' }
$nativeManagement = @(Get-VisibleNativeManagementHandles)
if (@(Get-VisibleManagementWindows).Count -ne 1 -or $nativeManagement.Count -ne 1 -or
    $nativeManagement[0] -ne $reopenedHandle) {
    throw 'После повторного открытия не подтверждено единственное видимое нативное окно управления.'
}
Assert-DockObservations

# Находит видимое нативное окно настроек по точному заголовку и PID тестового экземпляра.
function Get-OwnedSettingsHandles {
    param([string] $Title)
    Assert-OwnedProcess
    # handles накапливает совпадения, visitor проверяет каждое окно до чтения заголовка.
    $handles = [Collections.Generic.List[long]]::new()
    $visitor = [ObsWindowInspection+WindowVisitor] {
        param([IntPtr] $window, [IntPtr] $parameter)
        # window принадлежит перечислению Win32, owner получает его PID. text нужен только для собственных окон.
        $owner = [uint32]0
        $null = [ObsWindowInspection]::GetWindowThreadProcessId($window, [ref]$owner)
        if ($owner -eq $ObsProcessId -and [ObsWindowInspection]::IsWindowVisible($window)) {
            $text = [Text.StringBuilder]::new(1024)
            $null = [ObsWindowInspection]::GetWindowText($window, $text, $text.Capacity)
            if ($text.ToString() -ceq $Title) { $handles.Add($window.ToInt64()) }
        }
        return $true
    }
    $null = [ObsWindowInspection]::EnumWindows($visitor, [IntPtr]::Zero)
    $handles.ToArray()
}

# Переключает принадлежащий тесту экземпляр OBS на названный профиль через штатное меню.
function Select-OwnedBroadcastProfile {
    param([ValidateSet('Isolated', 'HotkeyCheck')][string] $ProfileName)
    if (-not (Prepare-OwnedMainForeground).Verified) { throw 'Не удалось подготовить собственное меню профилей.' }
    # profileMenuNames содержит варианты локализованного пункта с отображаемой мнемоникой.
    $profileMenuNames = if ($russian) { @('Профиль (P)', 'Профиль') } else { @('Profile') }
    # menuCondition ограничивает поиск пунктами меню собственного окна.
    $menuCondition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::MenuItem)
    # profileMenus содержит видимый пункт верхнего меню, через который меняется текущий профиль OBS.
    $profileMenus = @($main.FindAll([System.Windows.Automation.TreeScope]::Descendants, $menuCondition) |
        Where-Object { $_.Current.Name -cin $profileMenuNames -and -not $_.Current.IsOffscreen })
    if ($profileMenus.Count -ne 1) { throw 'Не найдено единственное штатное меню профилей OBS.' }
    Assert-OwnedElement $profileMenus[0]
    $profileMenus[0].GetCurrentPattern([System.Windows.Automation.ExpandCollapsePattern]::Pattern).Expand()
    # nameCondition выбирает точную тестовую запись в открытом меню профилей.
    $nameCondition = [System.Windows.Automation.AndCondition]::new($menuCondition,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::NameProperty, $ProfileName))
    Wait-Condition {
        @($profileMenus[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $nameCondition)).Count -eq 1
    } ('В меню OBS не найден профиль ' + $ProfileName)
    # profileEntry принадлежит собственному меню. После его вызова заголовок OBS подтверждает смену.
    $profileEntry = $profileMenus[0].FindFirst([System.Windows.Automation.TreeScope]::Descendants, $nameCondition)
    Assert-OwnedElement $profileEntry
    $profileEntry.GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
    Wait-Condition { $main.Current.Name.Contains(': ' + $ProfileName + ' - ') } ('OBS не переключился на профиль ' + $ProfileName)
}

# Назначает или удаляет клавиши в основном сценарии, либо читает комбинации проверяемого профиля.
function Test-OwnedBroadcastHotkeys {
    param([ValidateSet('Standard', 'Empty', 'Saved')][string] $AssignmentCheck = 'Standard')
    Assert-OwnedElement $main
    if ([ObsWindowInspection]::GetDpiForWindow([IntPtr]::new($MainWindowHandle)) -ne 96) {
        throw 'Для проверки горячих клавиш требуется масштаб Windows 100 %.'
    }
    # buttonCondition и settingsName ограничивают поиск штатной кнопкой настроек конкретной локали.
    $buttonCondition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::Button)
    $settingsName = if ($russian) { 'Настройки' } else { 'Settings' }
    # settingsButtons содержит доступную кнопку главного окна с точным названием.
    $settingsButtons = @($main.FindAll([System.Windows.Automation.TreeScope]::Descendants, $buttonCondition) |
        Where-Object { $_.Current.Name -ceq $settingsName -and -not $_.Current.IsOffscreen })
    if ($settingsButtons.Count -ne 1) { throw 'Не найдена единственная кнопка настроек OBS.' }
    Assert-OwnedElement $settingsButtons[0]
    $settingsButtons[0].GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
    Wait-Condition { @(Get-OwnedSettingsHandles $settingsName).Count -eq 1 } 'OBS не открыл диалог настроек.'
    # dialogHwnd и dialog связывают проверенное нативное окно с собственным элементом UIA.
    $dialogHwnd = [IntPtr]::new(@(Get-OwnedSettingsHandles $settingsName)[0])
    $dialog = [System.Windows.Automation.AutomationElement]::FromHandle($dialogHwnd)
    Assert-OwnedElement $dialog
    # pageName и pageCondition выбирают раздел горячих клавиш в списке навигации настроек.
    $pageName = if ($russian) { 'Горячие клавиши' } else { 'Hotkeys' }
    $pageCondition = [System.Windows.Automation.AndCondition]::new($navigationCondition,
        [System.Windows.Automation.PropertyCondition]::new([System.Windows.Automation.AutomationElement]::NameProperty, $pageName))
    # page — выбираемый раздел OBS, в котором должны появиться три строки плагина.
    $page = $dialog.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $pageCondition)
    if ($null -eq $page) { throw 'В настройках OBS отсутствует раздел горячих клавиш.' }
    Assert-OwnedElement $page
    # bounds содержит экранный прямоугольник строки. point переводит его центр в координаты диалога.
    $bounds = $page.Current.BoundingRectangle
    $point = [ObsWindowInspection+Point]::new()
    $point.X = [int]($bounds.Left + $bounds.Width / 2)
    $point.Y = [int]($bounds.Top + $bounds.Height / 2)
    Assert-OwnedElement $dialog
    if ($bounds.IsEmpty -or $page.Current.IsOffscreen -or
        -not [ObsWindowInspection]::ScreenToClient($dialogHwnd, [ref]$point) -or
        $point.X -lt 0 -or $point.Y -lt 0 -or $point.X -gt 32767 -or $point.Y -gt 32767) {
        throw 'Не подтверждены координаты строки горячих клавиш в собственном диалоге.'
    }
    # position кодирует пиксели в LPARAM. Qt меняет страницу при щелчке по строке QListWidget.
    $position = [IntPtr]::new($point.X -bor ($point.Y -shl 16))
    if (-not [ObsWindowInspection]::PostMessageW($dialogHwnd, 0x0201, [IntPtr]::new(1), $position) -or
        -not [ObsWindowInspection]::PostMessageW($dialogHwnd, 0x0202, [IntPtr]::Zero, $position)) {
        throw 'Не удалось выбрать страницу горячих клавиш OBS.'
    }
    # editCondition отличает поля ввода комбинации от одноимённых подписей.
    $editCondition = [System.Windows.Automation.PropertyCondition]::new(
        [System.Windows.Automation.AutomationElement]::ControlTypeProperty, [System.Windows.Automation.ControlType]::Edit)
    # filters находит видимые редакторы страницы. Наличие OBSHotkeyEdit подтверждает её фактическое открытие.
    Wait-Condition {
        @($dialog.FindAll([System.Windows.Automation.TreeScope]::Descendants, $editCondition) |
            Where-Object { -not $_.Current.IsOffscreen -and $_.Current.ClassName -ceq 'OBSHotkeyEdit' }).Count -gt 0
    } 'Страница горячих клавиш OBS не показала редакторы назначений.'
    # filters содержит только обычное видимое поле поиска по названию.
    $filters = @($dialog.FindAll([System.Windows.Automation.TreeScope]::Descendants, $editCondition) |
        Where-Object { -not $_.Current.IsOffscreen -and $_.Current.ClassName -ceq 'QLineEdit' })
    if ($filters.Count -eq 1) {
        Assert-OwnedElement $filters[0]
        $filters[0].GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern).SetValue('GOST Restreamer')
    }
    # captions и keys задают точные подписи и разные тестовые сочетания для трёх действий.
    $captions = if ($russian) { @('Пауза', 'Возобновить', 'Завершить эфир') } else { @('Pause', 'Resume', 'End broadcast') }
    $keys = @('F13', 'F14', 'F15')
    # index связывает каждое действие только с его тестовым сочетанием.
    for ($index = 0; $index -lt $captions.Count; ++$index) {
        # label — полное доступное имя строки. rowCondition находит строку и отдельную подпись.
        $label = 'GOST Restreamer — ' + $captions[$index]
        $rowCondition = [System.Windows.Automation.PropertyCondition]::new(
            [System.Windows.Automation.AutomationElement]::NameProperty, $label)
        # rows исключает простой текст подписи и требует единственный контейнер поля назначения.
        $rows = @($dialog.FindAll([System.Windows.Automation.TreeScope]::Descendants, $rowCondition) |
            Where-Object { $null -ne $_.FindFirst([System.Windows.Automation.TreeScope]::Descendants, $editCondition) })
        if ($rows.Count -ne 1) {
            # observed показывает только классы, имена и типы элементов настроек текущего OBS.
            $observed = @($dialog.FindAll([System.Windows.Automation.TreeScope]::Descendants, $processCondition) |
                Where-Object { -not $_.Current.IsOffscreen } | Select-Object -First 40 | ForEach-Object {
                    $_.Current.ClassName + '/' + $_.Current.ControlType.ProgrammaticName + '/' + $_.Current.Name
                })
            throw ('В настройках не найдена единственная строка ' + $label + '. Видны: ' + ($observed -join ', '))
        }
        Assert-OwnedElement $rows[0]
        # editor и value дают рабочее поле и текущее значение, которое показывает OBS.
        $editor = $rows[0].FindFirst([System.Windows.Automation.TreeScope]::Descendants, $editCondition)
        Assert-OwnedElement $editor
        $value = $editor.GetCurrentPattern([System.Windows.Automation.ValuePattern]::Pattern)
        if ($AssignmentCheck -eq 'Empty') {
            if ($value.Current.Value -ne '') { throw ('В другом профиле осталась комбинация: ' + $label) }
        } elseif ($AssignmentCheck -eq 'Saved') {
            if ($value.Current.Value -cne $keys[$index]) { throw ('При возврате профиля потерялась комбинация: ' + $label) }
        } elseif ($Launch -eq 1) {
            if ($value.Current.Value -ne '') { throw ('Действию назначена клавиша по умолчанию: ' + $label) }
            $editor.SetFocus()
            Wait-Condition { $editor.Current.HasKeyboardFocus } ('Поле не получило фокус: ' + $label)
            # owner сверяет HWND перед отправкой сообщения, virtualKey соответствует F13, F14 или F15.
            $owner = [uint32]0
            $null = [ObsWindowInspection]::GetWindowThreadProcessId($dialogHwnd, [ref]$owner)
            Assert-OwnedElement $dialog
            $virtualKey = [IntPtr]::new(0x7C + $index)
            if ($owner -ne $ObsProcessId -or
                -not [ObsWindowInspection]::PostMessageW($dialogHwnd, 0x0100, $virtualKey, [IntPtr]::new(1)) -or
                -not [ObsWindowInspection]::PostMessageW($dialogHwnd, 0x0101, $virtualKey, [IntPtr]::new(3221225473L))) {
                throw ('Не удалось адресовать ввод полю настроек: ' + $label)
            }
            Wait-Condition { $value.Current.Value -ceq $keys[$index] } ('OBS не принял комбинацию: ' + $label)
        } else {
            if ($value.Current.Value -cne $keys[$index]) { throw ('Назначение не восстановилось: ' + $label) }
            # rowButtons соответствует порядку OBSHotkeyWidget: восстановить, очистить, добавить, удалить строку.
            $rowButtons = @($rows[0].FindAll([System.Windows.Automation.TreeScope]::Descendants, $buttonCondition))
            if ($rowButtons.Count -ne 4 -or -not $rowButtons[1].Current.IsEnabled) {
                throw ('Не подтверждена кнопка очистки единственной комбинации: ' + $label)
            }
            Assert-OwnedElement $rowButtons[1]
            $rowButtons[1].GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
            Wait-Condition { $value.Current.Value -eq '' } ('Комбинация не очистилась: ' + $label)
        }
    }
    # acceptButtons содержит единственную кнопку, которой OBS сохраняет изменения в текущем профиле.
    $acceptButtons = @($dialog.FindAll([System.Windows.Automation.TreeScope]::Descendants, $buttonCondition) |
        Where-Object { $_.Current.Name -cin @('OK', 'ОК') -and -not $_.Current.IsOffscreen })
    if ($acceptButtons.Count -ne 1) { throw 'Не найдена кнопка подтверждения настроек OBS.' }
    Assert-OwnedElement $acceptButtons[0]
    $acceptButtons[0].GetCurrentPattern([System.Windows.Automation.InvokePattern]::Pattern).Invoke()
    Wait-Condition { @(Get-OwnedSettingsHandles $settingsName).Count -eq 0 } 'OBS не закрыл сохранённые настройки.'
    [pscustomobject]@{ Listed = 3; Assigned = ($Launch -eq 1); RestoredAndCleared = ($Launch -eq 2) }
}

# broadcastHotkeys содержит результат проверки сочетаний в собственном OBS, включая переключение профилей.
$broadcastHotkeys = if ($VerifyBroadcastHotkeys) { Test-OwnedBroadcastHotkeys }
if ($VerifyBroadcastHotkeys -and $Launch -eq 1) {
    Select-OwnedBroadcastProfile HotkeyCheck
    $null = Test-OwnedBroadcastHotkeys -AssignmentCheck Empty
    Select-OwnedBroadcastProfile Isolated
    $null = Test-OwnedBroadcastHotkeys -AssignmentCheck Saved
    $broadcastHotkeys | Add-Member -NotePropertyName ProfilesVerified -NotePropertyValue $true
}

$owned = [Diagnostics.Process]::GetProcessById($ObsProcessId)
# Файловые версии/пути берутся из реально загруженных модулей. Итоговые Activation* поля отдельно
# сообщают подготовку и наблюдение фокуса: успешный остальной сценарий не доказывает активацию автоматически.
try {
    Assert-OwnedProcess
    $runtimeDirectory = (Split-Path -Parent $executable).TrimEnd('\', '/')
    $runtime = @($owned.Modules | Where-Object { $_.ModuleName -in @('Qt6Core.dll', 'Qt6Gui.dll', 'Qt6Widgets.dll') })
    if ($runtime.Count -ne 3) { throw 'Не подтверждены три загруженных модуля Qt.' }
    foreach ($module in $runtime) {
        if ((Split-Path -Parent $module.FileName) -ne $runtimeDirectory -or
            $module.FileVersionInfo.ProductVersion -notmatch '^6\.11\.1(?:\D|$)') {
            throw 'Загруженный Qt не соответствует изолированному runtime 6.11.1.'
        }
    }
    $pluginModules = @($owned.Modules | Where-Object { $_.ModuleName -ieq 'gost-restreamer-obs-plugin.dll' })
    if ($pluginModules.Count -ne 1 -or $pluginModules[0].FileName -ine $ExpectedPluginPath) {
        throw 'Загружена не единственная DLL из согласованного каталога плагина.'
    }
    $pluginHasher = [Security.Cryptography.SHA256]::Create()
    try {
        $pluginStream = [IO.File]::OpenRead($pluginModules[0].FileName)
        try {
            $actualPluginHash = [BitConverter]::ToString($pluginHasher.ComputeHash($pluginStream)).Replace('-', '')
        } finally {
            $pluginStream.Dispose()
        }
    } finally {
        $pluginHasher.Dispose()
    }
    if ($actualPluginHash -ine $ExpectedPluginSHA256) { throw 'Загруженная DLL отличается от проверяемой сборки.' }
    [pscustomobject]@{
        Check = 'ObsUi'; Locale = $Locale; ProcessId = $ObsProcessId; ManagementHandle = $managementHandle
        Launch = $Launch; DockVisibilityRestored = ($Launch -eq 2); DockPositionVerified = ($Launch -eq 2)
        DockLeft = $dockPosition.Left; DockTop = $dockPosition.Top; DockStreamAndIdleVerified = $true
        DockScreenshot = $dockScreenshot
        ChatOverlay = $chatOverlay
        BroadcastHotkeys = $broadcastHotkeys
        Pages = $pages.Count; ToolsMenuReuse = $true; DockSettingsAbsent = $true; CloseHideReopen = $true; MinimizeRestore = $minimizeVerified
        ReopenedHandle = $reopenedHandle; NativeHandleRecreated = ($reopenedHandle -ne $managementHandle)
        SelectedSectionPreserved = $true
        ActivationAfterToolsMenu = $activationAfterToolsMenu; ActivationAfterRestore = $activationAfterRestore
        ForegroundBeforeToolsMenu = $foregroundBeforeToolsMenu; ForegroundBeforeRestore = $foregroundBeforeRestore
        ForegroundBeforeDock = $foregroundBeforeDock; DockMenuExpandState = $dockMenuExpandState
        ForegroundBeforeInitialToolsMenu = $foregroundBeforeInitialToolsMenu; ForegroundBeforeReopen = $foregroundBeforeReopen
        ActivationSetupVerified = ($foregroundBeforeToolsMenu.Verified -and ($null -eq $foregroundBeforeRestore -or $foregroundBeforeRestore.Verified))
        ActivationVerified = ($foregroundBeforeToolsMenu.Verified -and $activationAfterToolsMenu -and
            ($null -eq $foregroundBeforeRestore -or ($foregroundBeforeRestore.Verified -and $activationAfterRestore)))
        PluginPath = $pluginModules[0].FileName; PluginSHA256 = $actualPluginHash
        QtRuntime = @($runtime | ForEach-Object { @{ Path = $_.FileName; Version = $_.FileVersionInfo.ProductVersion } })
    } | ConvertTo-Json -Depth 4 -Compress
} finally {
    $owned.Dispose()
}
