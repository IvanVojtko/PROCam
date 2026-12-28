// Exercise the actual QML bracket selection functions without a Qt build.
const assert=require('assert'), fs=require('fs'), vm=require('vm'), path=require('path');
const read=p=>fs.readFileSync(path.join(__dirname,'..',p),'utf8');
const source=read('src/capture/CaptureView.qml');
const c={Settings:{mode:{camera2CaptureFormat:'raw',rawCaptureBracket:'off'}},panorama:{active:false}};vm.createContext(c);
vm.runInContext(source.match(/    function _camera2BracketSteps\(\) \{[\s\S]*?\n    \}/)[0],c);
for(const [setting,expected] of [['off',[]],['ev1',[0,-2]],['ev2',[0,-4]],['ev3',[0,-6]]]) {
 c.Settings.mode.rawCaptureBracket=setting;
 assert.equal(JSON.stringify(c._camera2BracketSteps()),JSON.stringify(expected));
}
// A stale "burst" value from older versions is not a pair.
c.Settings.mode.rawCaptureBracket='burst';
assert.equal(c._camera2BracketSteps().length,0);
c.Settings.mode.rawCaptureBracket='ev3';
// A six-stop pair keeps the base exposure and requests 1/64 of its shutter time.
assert.equal(c._camera2BracketSteps()[0],0);
assert.equal(64000000*Math.pow(2,c._camera2BracketSteps()[1]),1000000);
for(const setting of ['off','ev1','ev2','ev3']) {
 c.Settings.mode.rawCaptureBracket=setting;
 c.Settings.mode.camera2CaptureFormat='jpeg';
 assert.equal(c._camera2BracketSteps().length,0);
}
// Panorama photos are single frames, also in RAW.
c.Settings.mode.camera2CaptureFormat='raw';
c.Settings.mode.rawCaptureBracket='ev2';
c.panorama.active=true;
assert.equal(c._camera2BracketSteps().length,0);
c.panorama.active=false;
assert.equal(c._camera2BracketSteps().length,2);
const labels={qsTrId:id=>id};vm.createContext(labels);
vm.runInContext(read('src/settings.qml').match(/    function rawCaptureBracketLabel\(mode\) \{[\s\S]*?\n    \}/)[0],labels);
assert.equal(labels.rawCaptureBracketLabel('ev3'),'procam-bracket-6-stop-pair');
assert(!source.includes('combineBracketImages'));
assert(source.includes('if (captureView._warmRawReady) {'));
assert(source.includes('onRawBracketFrameReady:'));
const bridge=read('sfos-camera2-bridge/android/preview.c');
assert(!bridge.includes('raw_bracket_next_image'));
assert(bridge.includes('context->raw_bracket_result[i].timestamp_ns == timestamp'));
assert(bridge.includes('command.bracket_count >= 2'));
// Equal-exposure bursts: results fill the first matching slot still waiting.
assert(bridge.includes('raw_bracket_result_status[index],\n                                         memory_order_acquire) == 0'));
assert(!bridge.includes('context->raw_bracket_requests[index] == request'));
assert(bridge.includes('ACaptureRequest_getConstEntry(request, ACAMERA_SENSOR_EXPOSURE_TIME'));
assert(bridge.includes('capture->generation != atomic_load_explicit'));
assert(source.includes('_camera2BracketQueue.length > 0 || _camera2BracketMerging'));
assert(read('src/camera2preview.cpp').includes('if (metadataIndex < 0) return;'));
assert(read('src/camera2preview.cpp').includes('count != 2 || count != metadataPaths.count()'));
const extensions=read('src/declarativecameraextensions.cpp');
assert(!extensions.includes('combineBracketJpegs'));
assert(extensions.includes('model.append(QStringLiteral("ev3"))'));
// Non-build checks: the native helper now accepts -6 and retains range clamping.
const shutterHelper=extensions.split('QString DeclarativeCameraExtensions::camera2BracketShutterNs(')[1].split('QStringList DeclarativeCameraExtensions::camera2ShutterModel')[0];
assert(shutterHelper.includes('ev < -6'));
assert(shutterHelper.includes('qBound(range[0].toDouble(),'));
assert(shutterHelper.includes('time * std::pow(2.0, ev), double(m_camera2MaxShutterNs)'));
assert(source.includes('Shutter limit: reduced bracket separation'));
assert(extensions.includes('if (m_bracketCount >= 2) return stageRawBracketFrame();'));
// HDR is a global switch, not a bracket option; it routes through the RAW burst in any format.
assert(!extensions.includes('model.append(QStringLiteral("burst"))'));
assert(extensions.includes('bool DeclarativeCameraExtensions::camera2BurstSupported('));
assert(source.includes('Settings.mode.camera2CaptureFormat === "jpeg" && !captureView._camera2BurstPlan'));
assert(read('src/camera2preview.cpp').includes('QByteArrayLiteral("capture-raw-burst ")'));
// JPEG mode renders single shots from RAW16 too; the HAL's JPEG is only the fallback.
const settingsSource=read('src/settings.qml'), cameraSource=read('camera.qml');
assert(settingsSource.includes('function camera2JpegFromRaw(cameraId)'));
assert(source.includes('&& !(captureView._camera2JpegFromRaw && captureView._warmRawReady)'));
assert(source.includes('&& (_camera2HdrCapture || _camera2JpegFromRaw'));
assert(source.includes('captureView._camera2JpegFromRaw ? "enhanced" : Settings.mode.rawRenderEngine'));
assert(cameraSource.includes('&& !hdrCapture && !jpegFromRaw'));
assert(cameraSource.includes('&& (hdrCapture || jpegFromRaw'));
// Camera switching: flip + ultra-wide icons from Camera2 roles, preview from sensor orientation.
const overlaySource=read('src/settings/SettingsOverlay.qml');
assert(!overlaySource.includes('CameraLensSelector {'));
// One deck for Auto and Pro: a single camera switch.
assert.equal(overlaySource.split('CameraSwitchButtons {').length - 1, 1);
assert(read('src/settings/CameraSwitchButtons.qml').includes('Settings.camera2CameraRoles()'));
assert(extensions.includes('QVariantMap DeclarativeCameraExtensions::camera2CameraRoles()'));
assert(extensions.includes('.value(QStringLiteral("sensor_orientation")).toInt(-1)'));
assert(bridge.includes('ACAMERA_LENS_FACING') || read('sfos-camera2-bridge/android/camera2_bridge.c').includes('ACAMERA_LENS_FACING'));
assert(cameraSource.includes('lensFacing === "front"'));
console.log('Bracket selection, JPEG exclusion and capture wiring checks passed.');

const parser=read('sfos-camera2-bridge/android/preview_commands.h');
assert(bridge.includes('return preview_parse_capture_command(line, command);'));
assert(!bridge.includes('sscanf(line, "capture-raw '));
assert(parser.includes('!strcmp(name, "capture-raw")'));
assert(parser.includes('!strcmp(name, "capture-raw-bracket")'));
assert(parser.includes('!strcmp(name, "capture-raw-burst")'));
// Auto-exposure bursts (cameras that meter beyond their manual range).
assert(parser.includes('!strcmp(name, "capture-raw-burst-auto")'));
assert(read('src/camera2preview.cpp').includes('QByteArrayLiteral("capture-raw-burst-auto ")'));
assert(source.includes('burst.autoExposure === true'));
assert(source.includes("scene.autoExposure = !(Number(Settings.mode.rawCaptureShutterNs) > 0)"));
assert(bridge.includes('"command-error"'));
assert(read('src/camera2preview.cpp').includes('frames received)'));

// Capture rotation: rear cameras keep the old table (sensor 90), front cameras
// subtract the device rotation from their own mounting.
{
  const r={Orientation:{Portrait:1,Landscape:2,PortraitInverted:4,LandscapeInverted:8},
           captureView:{orientation:1}, _camera2ResolvedCameraId:'0',
           facing:{'0':'back','1':'front','9':'unknown'}, sensor:{'0':90,'1':270,'9':90},
           Settings:{global:{frontFacingDeviceId:''}}};
  r.Settings.camera2LensFacing=id=>r.facing[id];
  r.Settings.camera2PreviewOrientation=(id,fallback)=>r.sensor[id]!==undefined?r.sensor[id]:fallback;
  vm.createContext(r);
  vm.runInContext(source.match(/    function _camera2DeviceRotation\(\) \{[\s\S]*?\n    \}/)[0],r);
  const O=r.Orientation;
  const rot=(id,o)=>{r._camera2ResolvedCameraId=id;r.captureView.orientation=o;return r._camera2DeviceRotation();};
  assert.deepEqual([O.Portrait,O.Landscape,O.PortraitInverted,O.LandscapeInverted].map(o=>rot('0',o)),[90,0,270,180]);
  assert.deepEqual([O.Portrait,O.Landscape,O.PortraitInverted,O.LandscapeInverted].map(o=>rot('1',o)),[270,0,90,180]);
  r.sensor['1']=90; // a front sensor mounted like a rear one
  assert.equal(rot('1',O.Portrait),90);
  assert.equal(rot('1',O.Landscape),180);
  assert.equal(rot('9',O.Portrait),90); // unknown facing behaves as before
  console.log('Capture rotation checks passed.');
}

// Cameras without RAW: HDR bursts stream YUV (I420) through the same burst path.
{
  const preview=read('sfos-camera2-bridge/android/preview.c'), qml=read('camera.qml');
  assert(preview.includes(': context->raw_yuv ? AIMAGE_FORMAT_YUV_420_888'));
  assert(preview.includes('context->raw_jpeg ? "JPEG" : context->raw_yuv ? "I420" : "RAW16"'));
  // A refused second YUV stream falls back to JPEG before dropping the stream.
  assert(preview.includes('failed (status %d); trying JPEG'));
  // The requested burst size is validated against the stream's own format
  // (device 2026-10-31: a YUV size checked against RAW16 dropped the stream).
  assert(preview.includes('context.raw_yuv ? AIMAGE_FORMAT_YUV_420_888 : AIMAGE_FORMAT_RAW16,\n                raw_width, raw_height)'));
  assert(preview.includes('raw_error=%s raw_size=%dx%d raw_format=%s'));
  assert(preview.includes('frame_context.noise_reduction = 0;'));
  assert(preview.includes('ACAMERA_EDGE_MODE, ACAMERA_EDGE_MODE_OFF'));
  assert(read('src/camera2preview.cpp').includes('QStringLiteral("--raw-format") << m_rawCaptureFormat'));
  assert(qml.includes('rawCaptureFormat: Settings.camera2BurstFormat(cameraId) === "yuv" ? "yuv" : "raw16"'));
  assert(read('src/rawpipeline.cpp').includes('return renderYuvImage(metadataPaths, settings, image, info);'));
  console.log('YUV burst wiring checks passed.');
}

// Bursts are merged in a background queue: the capture completes once the
// frames are staged, the photo is added when its merge finishes.
{
  const ext=read('src/declarativecameraextensions.cpp');
  assert(ext.includes('m_burstJobs.append(job);'));
  assert(ext.includes('job.directory = QSharedPointer<QTemporaryDir>(m_rawBracketDirectory.take());'));
  assert(ext.includes('emit burstRendered(job.target);'));
  assert(source.includes('camera._completeQueuedCamera2Capture()'));
  assert(source.includes('&& extensions.pendingRenders < 3'));
  assert(source.includes('onBurstRendered: {'));
  console.log('Burst queue wiring checks passed.');
}

// Android-style UI: instant thumbnail, tap brightness, swipes + mode tabs, motion.
{
  const overlay=read('src/settings/SettingsOverlay.qml'), capture=read('src/capture/CaptureOverlay.qml');
  const preview=read('src/camera2preview.cpp'), exposure=read('src/capture/ExposureController.qml');
  assert(preview.includes('QString Camera2Preview::saveThumbnail(int captureRotation)'));
  // Made just after the shutter flash starts, not before it.
  assert(source.includes('camera2Viewfinder.saveThumbnail(captureView._camera2CaptureRotation())'));
  assert(source.includes('camera2ThumbnailTimer.restart()'));
  assert(overlay.includes('pendingSource: captureView ? captureView.pendingThumbnail : ""'));
  assert(exposure.includes('+ tapEv'));
  assert(capture.includes('captureView.setTapExposure('));
  assert(overlay.includes('overlay.flipCamera()') && overlay.includes('if (swiped) return'));
  assert(overlay.includes('CaptureModeTabs {'));
  assert(read('src/CameraPage.qml').includes('&& page.galleryActive'));
  assert(capture.includes('scale: pressed && containsMouse ? 0.88 : 1.0'));
  assert(preview.includes('Keep a blurred, dimmed last frame'));
  console.log('Android-style UI checks passed.');
}

// Video shares the floating photo layout (simple deck, tabs, zoom pill,
// fullscreen viewfinder) instead of the legacy Jolla controls.
{
  const overlay=read('src/settings/SettingsOverlay.qml');
  assert(overlay.includes('readonly property bool active: Settings.global.captureMode === "image" || video'));
  assert(overlay.includes('visible: opacity > 0.0 && !camera2BottomDeck.active\n'));
  // ProCam's recorder records with any camera (ultra-wide button too);
  // gst-droid video only flips front and rear.
  assert(overlay.includes('flipOnly: camera2BottomDeck.video && !Settings.global.camera2Video'));
  assert(!overlay.includes('onClicked: Settings.global.captureMode = "video"'));
  assert(read('camera.qml').includes('fillMode: Settings.global.viewfinderFill ? VideoOutput.PreserveAspectCrop'));
  assert(read('src/capture/CaptureOverlay.qml').includes('captureView.showVideoBrightness()'));
  console.log('Video layout checks passed.');
}

// Warm captures (JPEG, RAW, burst) focus first: continuous AF is locked (AF
// trigger) and released after, "auto" scans once at the shutter. Nothing else
// moves the lens in "auto" without a tap, so Normal mode asks for continuous.
// The per-frame focus state and the real focus mode go into the sidecar.
{
  const preview=read('sfos-camera2-bridge/android/preview.c'), settings=read('src/settings.qml');
  assert.equal(preview.split('preview_lock_focus(\n').length - 1, 3);
  // The focus check's position, when there is one, comes before the lock.
  assert.equal(preview.split('!focus_checked && preview_lock_focus(\n').length - 1, 3);
  const lock=preview.slice(preview.indexOf('static bool preview_lock_focus('), preview.indexOf('static void preview_unlock_focus('));
  assert(lock.includes('context->focus_mode == SFOS_CAMERA2_FOCUS_AUTO') && lock.includes('preview_focus_once(context, session, preview_request);'));
  assert(lock.indexOf('context->focus_x >= 0.0f') < lock.indexOf('preview_focus_once('), 'a tap keeps its own focus');
  assert(preview.includes('.onCaptureCompleted = preview_focus_trigger_completed'));
  assert.equal(preview.split('preview_clear_focus_regions(').length - 1, 5);
  assert(!preview.includes('focus_mode_requested\\":\\"continuous'));
  assert(preview.includes('preview_focus_mode_name(context->focus_mode),'));
  assert(settings.includes('defaults.rawCaptureFocusMode = "continuous"'));
  assert(settings.includes('"rawCaptureFocusMode": "continuous",'));
  assert(preview.includes('ACAMERA_CONTROL_AF_TRIGGER_START') && preview.includes('ACAMERA_CONTROL_AF_TRIGGER_CANCEL'));
  assert(preview.includes('\\"lens_focus_distance\\":%.6f'));
  console.log('Focus lock checks passed.');
}

// Night mode: a moon offered in dark scenes, a long-frame burst plan and the
// renderer's night lift; RAW files and the photo aspect in Normal mode too.
{
  const overlay=read('src/settings/SettingsOverlay.qml'), settings=read('src/settings.qml');
  assert(settings.includes('property bool nightMode: false'));
  assert(overlay.includes('(captureView.sceneDark || Settings.nightMode)') && overlay.includes('MoonIcon {'));
  assert(source.includes('&& (Settings.global.hdrBurst || Settings.nightMode)'));
  assert(source.includes('_camera2NightCapture, scene)') && source.includes('metadata.night_mode = _camera2NightCapture'));
  assert(source.includes('exposure >= (metered ? 1.2e11 : 3.5e11)') && source.includes('exposure >= (metered ? 0.7e11 : 2e11)'));
  // RAW-metered night bursts do not clip what is lit: offered earlier, with
  // a hint under the top bar when the scene turns dark.
  assert(source.includes('readonly property bool _nightRawMetered: Settings.global.rawMetering'));
  assert(overlay.includes('//% "Dark scene: try Night mode"') && overlay.includes('qsTrId("procam-night-hint-dark-scene")') && overlay.includes('onClicked: Settings.nightMode = true'));
  assert(overlay.includes('Date.now() - nightHint.lastShownMs > 60000'));
  assert(read('src/capture/CaptureOverlay.qml').includes('captureView.nightCaptureRunning'));
  assert(source.includes('onSceneDarkChanged: if (!sceneDark) Settings.nightMode = false'));
  assert(read('src/capture/MoonIcon.qml').includes('source: lit ? "moon-lit.svg" : "moon.svg"'));
  // Up to 16 RAW frames for the plan to use (night mode always, a normal
  // burst at very high gain); YUV bursts stay at 8.
  assert(read('src/declarativecameraextensions.cpp').includes('night || !yuv ? 16 : 8, yuv, night, burstScene);'));
  // RAW metering: the viewfinder asks the bridge for a measured RAW frame
  // and the burst plan gets the sensor's headroom from it.
  {
    const preview = read('src/camera2preview.cpp');
    assert(preview.includes('m_process->write("capture-raw-meter\\n")'));
    assert(preview.includes('parsedFields.contains(QStringLiteral("raw-meter"))'));
    assert(preview.includes('info.insert(QStringLiteral("rawPeak"), m_rawMeter.peak);'));
    assert(preview.includes('|| m_previewCaptureRunning || m_recording) {'));
    const bridge = read('sfos-camera2-bridge/android/preview.c');
    assert(bridge.includes('command.type == PREVIEW_COMMAND_CAPTURE_RAW_METER'));
    assert(bridge.includes('"raw-meter=1 iso=%d shutter=%lld peak=%.4f bright=%.4f clipped=%.5f'));
    const extensions = read('src/declarativecameraextensions.cpp');
    // Scaled to the metered exposure; a clipped reading stays clipped.
    assert(extensions.includes('RawPipeline::applyRawReading(&burstScene, scene.value(QStringLiteral("rawPeak")).toDouble(),'));
    assert(extensions.includes('meteredExposure / rawExposure, night);'));
    const pipelineMath = read('src/rawpipelinemath.cpp');
    assert(pipelineMath.includes('scene->rawPeak = scaledRawLevel(peak, ratio);'));
    assert(read('camera.qml').includes('rawMetering: Settings.global.rawMetering && hdrCapture && rawCaptureFormat === "raw16"\n                     && !videoMode\n'));
    assert(settings.includes('property bool rawMetering: true'));
    assert(read('camera.qml').includes('focusCheck: Settings.global.focusCheck && rawCaptureFormat === "raw16"\n                    && !videoMode\n'));
    assert(settings.includes('property bool focusCheck: true'));
    // Night mode meters too (the brightest 1% keeps lit walls unclipped).
    assert(!read('camera.qml').includes('&& !videoMode && !Settings.nightMode'));
    assert(preview.includes('info.insert(QStringLiteral("rawBright"), m_rawMeter.bright);'));
    assert(extensions.includes('scene.value(QStringLiteral("rawBright"), -1.0).toDouble(),'));
    assert(pipelineMath.includes('scene->rawBright = scaledRawLevel(bright, ratio);'));
    // A torch changes the light: the measurement is dropped.
    assert(preview.includes('m_rawMeterStale = m_rawMeterRequestMs >= 0;'));
    // It is repeated every few seconds and once the phone has come to rest.
    assert(preview.includes('PreviewAnalysis::lightReadingHolds(nowMs, m_rawMeter.atMs, m_gyroMeter.stillMs(), RawMeterRefreshMs)'));
  }
  // The gyroscope's readings reach every burst with their time stamps, and
  // the frames get their shake written into their metadata for the merge.
  {
    assert(source.includes('camera2Viewfinder.addGyroReading(reading.x, reading.y, reading.z, reading.timestamp)'));
    assert(source.includes('active: captureView.effectiveActive && captureView._camera2HdrCapture'));
    assert(source.includes('shakeWeights: Settings.global.shakeWeights'));
    assert(settings.includes('property bool shakeWeights: true'));
    assert(read('src/camera2preview.cpp').includes('GyroTrace::shared().add(sample);'));
    const extensions = read('src/declarativecameraextensions.cpp');
    assert(extensions.includes('appendRawCaptureLog(annotateBurstShake(paths,'));
    assert(extensions.includes('context.insert(QStringLiteral("gyro_blur_px")'));
    // Frame metadata is rewritten whole: the location consent stays as captured.
    assert(!extensions.slice(extensions.indexOf('static QString annotateBurstShake'),
                             extensions.indexOf('bool DeclarativeCameraExtensions::combineRawBurst')).includes('enrichSidecar'));
    assert(read('src/rawpipeline.cpp').includes('metadata[i].value(QStringLiteral("gyro_blur_px"))'));
  }
  // A document scan focuses on the document's print first and gives the
  // focus back afterwards; the scan's paper is made white.
  {
    assert(source.includes('_focusOnDocument()\n        _pendingDocumentCorners = corners'));
    assert(source.split('captureView._releaseDocumentFocus()').length - 1 >= 3);
    assert(source.includes('documentWhitePaper: Settings.global.documentWhitePaper'));
    assert(settings.includes('property bool documentWhitePaper: true'));
    assert(read('src/camera2preview.cpp').includes('result.documentFocus = SceneScan::documentFocusPoint(luma, result.document.corners);'));
    assert(read('src/declarativecameraextensions.cpp').includes('const QImage white = SceneScan::whitenedPaper(scan, &paperShare, &whitePoint, &blackPoint);'));
  }
  // A scan is cut down to the document before the photo is moved into
  // place: the gallery kept showing the whole photo it had seen first under
  // that name. Every capture says whether it is one.
  {
    assert(source.includes('extensions.setDocumentCapture(captureView._camera2BracketBasePath,\n'
                           + '                                              captureView._pendingDocumentCorners || [],'));
    assert(source.includes('if (mimeType === "image/jpeg" && extensions.finishDocument(path))\n            return'));
    assert(!source.includes('_documentCaptures'));
    const extensions = read('src/declarativecameraextensions.cpp');
    assert(!extensions.includes('::cropDocument('));
    // The only moves of a photo into place that are not through publishPhoto
    // are its own and those of the photo details (JSON) and the DNG.
    const moves = extensions.split('PhotoStage::publish(').slice(1);
    assert(moves.filter(move => !move.startsWith('jsonSidecarPath(staged)')
                                && !move.startsWith('staged, targetPath, error)')).length === 1);
    assert(extensions.includes('    return PhotoStage::publish(staged, target, error);'));
    assert(extensions.split('!publishPhoto(staged, ').length - 1 === 3);
  }
  // A burst the camera could not take switches bursts off for it; a full
  // card, a folder that can't be written or a refused command does not.
  {
    const f = {}; vm.createContext(f);
    vm.runInContext(source.match(/        function _burstCameraFailure\(error\) \{[\s\S]*?\n        \}/)[0], f);
    const preview = read('src/camera2preview.cpp');
    for (const error of ['Camera2 warm RAW bracket failed', 'Camera2 RAW bracket timed out (',
                         'Camera2 preview stopped during capture']) {
      assert(preview.includes('QStringLiteral("' + error), error);
      assert(f._burstCameraFailure(error));
    }
    for (const error of ["Could not write the camera's frames to storage", 'Cannot write to folder ',
                         'The folder name is too long: ', 'Camera2 rejected capture command (code ']) {
      assert(preview.includes('QStringLiteral("' + error), error);
      assert(!f._burstCameraFailure(error));
    }
    assert(!f._burstCameraFailure('RAW bracket cancelled: camera changed'));
    assert(!f._burstCameraFailure('Could not retain RAW bracket frame'));
    assert(source.includes('&& _burstCameraFailure(error)'));
  }
  // The RAW/DNG file kept beside a photo is an extra: failing to write it is
  // reported and the photo goes on.
  {
    const extensions = read('src/declarativecameraextensions.cpp');
    const preserve = extensions.slice(extensions.indexOf('bool DeclarativeCameraExtensions::preserveRawCaptureFiles()'),
                                      extensions.indexOf('bool DeclarativeCameraExtensions::stageRawBracketFrame()'));
    assert(preserve.split('return false;').length - 1 === 1); // the capture snapshot only
    assert(preserve.indexOf('return false;') < preserve.indexOf('const bool saveRaw16'));
    assert(preserve.includes('emit rawExportFailed(error);'));
    assert(source.includes('onRawExportFailed: {'));
    // The staged frames keep the location the snapshot gave them.
    const stage = extensions.slice(extensions.indexOf('bool DeclarativeCameraExtensions::stageRawBracketFrame()'),
                                   extensions.indexOf('void DeclarativeCameraExtensions::removeWarmRawFrame()'));
    assert(stage.includes('ExifUtils::annotateSidecar(metadata, context, &error)') && !stage.includes('enrichSidecar'));
  }
  // A flash photo is a burst under the flash lit as a torch: lit at the
  // press, the burst planned once the exposure has settled, out when the
  // frames are taken or the capture ends any other way.
  {
    assert(settings.includes('property bool flashBurst: true'));
    assert(source.includes(': _camera2FlashTorchBurst ? "torch"'));
    assert(source.includes('if (flashShot && Settings.global.flashBurst && captureView._camera2BurstRequested()) {'));
    assert(source.split('captureView._endFlashTorchBurst()').length - 1 >= 5);
    assert(source.includes('onTriggered: captureView._endFlashTorchBurst()'));
    const bridge = read('sfos-camera2-bridge/android/preview.c');
    assert(bridge.includes('context.raw_flash = context.flash_mode == PREVIEW_FLASH_TORCH;'));
    assert(bridge.includes('if (raw_request) preview_configure_request(raw_request, &context, characteristics, 1);'));
    // Flash on keeps the viewfinder in the auto-flash AE mode as auto does:
    // the camera lights its focus assist on a tap only there.
    assert(/if \(!still && \(context->flash_mode == PREVIEW_FLASH_AUTO \|\|\s+context->flash_mode == PREVIEW_FLASH_ON\) &&/.test(bridge));
  }
  assert(read('sfos-camera2-bridge/android/preview_commands.h').includes('#define PREVIEW_MAX_RAW_BRACKET 16'));
  assert(read('src/camera2preview.cpp').includes('count > 16 ||'));
  assert(read('src/rawpipeline.cpp').includes('options.night = m.value(QStringLiteral("night_mode")).toBool();'));
  // RAW files follow the settings in Normal mode; Pro's JPEG format keeps none.
  assert(source.includes('(Settings.global.advancedMode && Settings.mode.camera2CaptureFormat === "jpeg")'));
  assert(settings.includes('property bool saveRawCaptureFiles: false'));
  assert(!read('settings/SettingsPage.qml').includes('label: "RAW capture files"\n        visible: Settings.global.advancedMode'));
  assert(overlay.includes('case "rawSave": return rawSaveSettingComponent'));
  // 16:9 from the per-camera aspect ratio, cropped by the renderer and shown by the viewfinder.
  assert(settings.includes('aspectRatio === CameraConfigs.AspectRatio_16_9 ? "16:9" : "4:3"'));
  // "Full" viewfinder: the photo takes the viewfinder's own shape.
  assert(source.includes('metadata.photo_aspect = camera2Viewfinder && camera2Viewfinder.capturedAspect'));
  assert(read('src/camera2preview.cpp').includes('PhotoAspect::fromSize(width(), height())'));
  // The top-bar chip goes Full ("20:9") -> 4:3 -> 16:9 for photos.
  assert(overlay.includes('captureView.camera2Viewfinder.fullAspectName'));
  assert(overlay.includes('Settings.mode.aspectRatio = CameraConfigs.AspectRatio_4_3\n                        Settings.global.viewfinderFill = false'));
  // Photo mode uses the photo aspect; video recorded from the viewfinder is
  // 16:9; panoramas the whole 4:3 frame.
  assert(read('camera.qml').includes('photoAspect: videoMode ? "16:9" : panoramaMode ? "4:3" : Settings.photoAspect'));
  assert(read('src/rawpipeline.cpp').includes('cropToAspect(image, aspect);'));
  console.log('Night mode, RAW and aspect checks passed.');
}

// Viewfinder: frames stay in sensor orientation; the GPU rotates, mirrors,
// sharpens and reuses one texture.
{
  const preview=read('src/camera2preview.cpp'), node=read('src/previewnode.cpp');
  assert(!preview.includes('frame = frame.transformed(QTransform().rotate(m_orientation));\n        }\n        if (m_mirror)'));
  assert(preview.includes('PreviewNode *node = static_cast<PreviewNode *>(oldNode);'));
  assert(preview.includes('m_histogramTimer.elapsed() >= 150'));
  assert(preview.includes('preview-stats camera='));
  assert(node.includes('glTexSubImage2D') && node.includes('new PreviewTexture(GL_RGB)'));
  // YUV transport: the bridge sends I420 (SF2Y), the shader converts it.
  assert(preview.includes('<< QStringLiteral("--preview-format") << QStringLiteral("yuv")'));
  assert(preview.includes('static const QByteArray yuvMagic("SF2Y", 4);'));
  assert(preview.includes('node->setYuvFrame(m_yuvFrame, m_yuvSize);'));
  assert(node.includes('y + 1.402 * v, y - 0.344136 * u - 0.714136 * v, y + 1.772 * u'));
  const bridge=read('sfos-camera2-bridge/android/preview.c');
  assert(bridge.includes("unsigned char header[16] = { 'S', 'F', '2', 'Y' };"));
  assert(bridge.includes('context.preview_yuv = (raw_format & SFOS_CAMERA2_PREVIEW_YUV_FRAMES) != 0;'));
  assert(read('sfos-camera2-bridge/sailfish/main.c').includes('raw_format | (preview_yuv ? SFOS_CAMERA2_PREVIEW_YUV_FRAMES : 0)'));
  // 1920x1440 viewfinder, 1440x1080 for a camera that refused RAW next to it.
  assert(read('src/declarativecameraextensions.cpp').includes('large ? QSize(1920, 1440) : QSize(1440, 1080));'));
  assert(read('camera.qml').includes('cameraId, largePreviewRefused.indexOf(cameraId) < 0)'));
  assert(node.includes('case 90: return QPointF(v, 1.0 - u);'));
  assert(read('src/src.pro').includes('previewnode.cpp'));
  console.log('Viewfinder rendering checks passed.');
}

// Landscape: the top bar stops at the deck column, so the PHOTO | VIDEO tabs
// at the deck's top are never covered by HDR and the aspect chip.
{
  const overlay=read('src/settings/SettingsOverlay.qml');
  assert(overlay.includes('+ (overlay.isPortrait || !camera2BottomDeck.active ? 0 : camera2BottomDeck.width)'));
  console.log('Landscape top bar checks passed.');
}

// Keep every burst frame (diagnostics, training data) and the pipeline's
// vectorizing build flags.
{
  const ext=read('src/declarativecameraextensions.cpp');
  assert(read('src/declarativecameraextensions.h').includes('Q_PROPERTY(bool keepBurstFrames MEMBER m_keepBurstFrames'));
  assert(ext.includes('if (m_bracketBurst && m_keepBurstFrames) {'));
  assert(ext.includes('(yuvFrame ? QLatin1String(".yuv")'));
  assert(source.includes('keepBurstFrames: Settings.global.keepBurstFrames'));
  assert(read('src/settings.qml').includes('property bool keepBurstFrames: false'));
  assert(read('settings/SettingsPage.qml').includes('//% "Keep every burst frame"'));
  assert(read('dconf/00-procam.txt').includes('saveRawCaptureFiles=false'));
  assert(read('src/src.pro').includes('QMAKE_CXXFLAGS_RELEASE += -O3 -fno-math-errno'));
  console.log('Burst frames and build flag checks passed.');
}

// Super-resolved detail is swapped in only above the measured noise, and not
// next to clipped samples (real burst: SR had doubled the grain on a wall).
{
  const math=read('src/rawpipelinemath.cpp');
  assert(math.includes('static const float DetailCoring = 2.0f;'));
  assert(math.includes('std::max(0.0f, 1.0f - 4.0f * clippedShare)'));
  console.log('Super-resolution noise checks passed.');
}

// Scene-aware bursts: motion and faces from the viewfinder, faces from the
// camera (bridge) and the base frame picked on detailed areas.
{
  const preview=read('src/camera2preview.cpp'), bridge=read('sfos-camera2-bridge/android/preview.c');
  assert(bridge.includes('ACAMERA_STATISTICS_FACE_DETECT_MODE,') && bridge.includes('"faces=%d rects=%s\\n"'));
  assert(preview.includes('m_motionMeter.update(luma, m_motionClock.elapsed());'));
  assert(preview.includes('QVariantMap Camera2Preview::sceneInfo() const'));
  assert(source.includes('metadata.faces = camera2Viewfinder && camera2Viewfinder.faces'));
  assert(read('src/rawpipeline.cpp').includes('options.faces = facesFrom(m);'));
  assert(read('src/rawpipelinemath.cpp').includes('const std::size_t top = std::max<std::size_t>(1, energy.size() / 10);'));
  assert(read('.github/workflows/tests.yml').includes('previewanalysis'));
  console.log('Scene-aware burst checks passed.');
}

// Refined tone for every camera; a refused or stalled shutter is announced
// and logged instead of doing nothing.
{
  assert(read('src/rawpipeline.h').includes('bool toneRefinements = true;'));
  const pipeline=read('src/rawpipeline.cpp');
  assert(pipeline.split('options.saturation').length >= 3 && pipeline.includes('options.saturation = 1.05;'));
  assert(read('src/rawpipelinemath.cpp').includes('applyClarity(y, outWidth, outHeight, clarity'));
  assert(source.includes('extensions.logCaptureEvent("capture refused " + _captureState())'));
  assert(source.includes('extensions.logCaptureEvent("capture without exposure results "'));
  assert(read('src/declarativecameraextensions.h').includes('Q_INVOKABLE void logCaptureEvent(const QString &message);'));
  console.log('Tone default and shutter diagnostics checks passed.');
}

// Auto exposure that keeps adjusting (front camera) does not block the
// shutter for more than a second; the refusal log carries the AE state.
{
  assert(read('src/capture/ExposureController.qml').includes('(fresh && (autoReady || clockMs - lastCommandMs > 1000))'));
  assert(source.includes('" ae=" + exposureLogic.resultAeState'));
  console.log('Auto exposure readiness checks passed.');
}

// Selfies: faces kept 1.5 s after detection drops, a backlit centre counts
// as the face on the front camera, and the face sets YUV exposure.
{
  const preview=read('src/camera2preview.cpp'), math=read('src/rawpipelinemath.cpp');
  assert(preview.includes('m_faceSeen.elapsed() < 1500') && preview.includes('PreviewAnalysis::backlitSubject(luma, &subject)'));
  assert(read('camera.qml').includes('selfieCamera: frontFacing'));
  assert(math.includes('under = std::min(under, std::max(-2.0, 2.2 * std::log2(std::max(0.03, scene.faceLuma) / 0.3)));'));
  assert(math.includes('std::pow(ratio, ratio > 1.0f ? 0.5f : 0.8f)'));
  assert(math.includes('fitFace(faceLevel, &shortGain, &longGain, std::max(longGain, 8.0));'));
  console.log('Selfie face handling checks passed.');
}

// Front / ultra-wide white balance pulled 60% towards neutral on both axes,
// faces left out of the measurement.
{
  const math=read('src/rawpipelinemath.cpp');
  assert(math.includes('std::pow(1.0 / ratio, 0.6)') && math.includes('if (faceMask && inFace(x, row)) continue;'));
  assert(math.includes('channelGain[2] = gain(blue / green);'));
  console.log('Neutral white balance checks passed.');
}

// Tone ends on the smooth layer and noise-aware clarity (no extra grain).
{
  const math=read('src/rawpipelinemath.cpp');
  assert(math.includes('toneEnds(smoothLuma[i]) + (curved - smoothLuma[i])'));
  assert(math.includes('const float floor = deviation.empty() ? 0.0f : 1.5f * 1.4826f'));
  console.log('Tone noise checks passed.');
}

// The screen stays on while ProCam's own recorder runs; the cover shows the
// newest capture (index 0 of the newest-first model), also after a new one.
{
  const page=read('src/CameraPage.qml');
  assert(/preventBlanking:[^}]*captureView\._camera2Recording/.test(page));
  const cover=read('cover/CameraCover.qml');
  assert(cover.includes('property int coverIndex: galleryActive ? galleryIndex : 0'));
  assert(!cover.includes('captureModel.count - 1'));
  assert(/target: captureModel\s*\n\s*onCountChanged: repositionTimer\.restart\(\)/.test(cover));
  console.log('Recording blanking and cover checks passed.');
}

// A photo tap focuses for a few seconds, then continuous focus again; a
// long-press locks (photo and video). The timer never resets focus in the
// middle of a capture.
{
  const overlay=read('src/capture/CaptureOverlay.qml'), view=read('src/capture/CaptureView.qml');
  assert(overlay.includes('if (captureView._captureOnFocus || !captureView._camera2PreviewActive) return'));
  assert(!overlay.includes('captureView.lockFocus(focusPoint)'));
  assert(overlay.includes('                captureView.setFocusPoint(focusPoint)'));
  assert(/else if \(captureView\.captureBusy\) \{[^}]*restart\(\)/.test(view));
  console.log('Tap focus checks passed.');
}

// Continuous AF already in focus: the lock trigger is sent without waiting.
{
  const preview=read('sfos-camera2-bridge/android/preview.c');
  const lock=preview.slice(preview.indexOf('static bool preview_lock_focus('), preview.indexOf('static void preview_unlock_focus('));
  assert(lock.includes('before == ACAMERA_CONTROL_AF_STATE_PASSIVE_FOCUSED'));
  assert(lock.indexOf('ACameraCaptureSession_capture(') < lock.indexOf('if (already_focused)'), 'the trigger is still sent');
  assert(lock.indexOf('if (already_focused)') < lock.indexOf('while (sfos_camera2_now_ms() - started < 1000)'));
  console.log('Focus wait checks passed.');
}

// The camera roll (and the cover) loads once the Camera2 viewfinder runs,
// also when the overlay was ready first.
{
  const view=read('src/capture/CaptureView.qml');
  assert(/on_Camera2PreviewActiveChanged: \{\s*if \(_camera2PreviewActive && captureOverlay\) loaded\(\)/.test(view));
  console.log('Camera roll loading checks passed.');
}

// Closing ProCam while photos render: the process stays until they are saved.
{
  const main=read('camera.cpp'), ext=read('src/declarativecameraextensions.cpp');
  assert(main.includes('app->setQuitOnLastWindowClosed(false);') && main.includes('finishPhotosBeforeQuit(app.data(), view.data());'));
  assert(main.includes('property("procamBusyRenders")') && main.includes('property("camera2CaptureBusy")'));
  assert(main.includes('unregisterService(QStringLiteral("com.procam.camera"))'));
  assert(read('application.pro').includes('QT += qml quick dbus') && read('rpm/procam.spec').includes('pkgconfig(Qt5DBus)'));
  // Every start and end of a render is reported.
  assert.equal(ext.split('reportBusyRenders();').length - 1, 8);
  console.log('Finish-before-quit checks passed.');
}

// Video mode keeps the front / rear flip on installs where Qt Multimedia's
// front camera id was never stored (Camera2's id is the fallback), the swipe
// uses the same flip, and the shutter shows "stop" with a pulsing ring for
// either recorder.
{
  const buttons=read('src/settings/CameraSwitchButtons.qml'), overlay=read('src/settings/SettingsOverlay.qml');
  const capture=read('src/capture/CaptureOverlay.qml');
  assert(buttons.includes('var front = Settings.global.frontFacingDeviceId || found.front'));
  assert(buttons.includes('onFrontFacingDeviceIdChanged: root.refresh()'));
  assert(/function flipCamera\(\) \{[^}]*cameraSwitchButtons\.flip\(\)/.test(overlay));
  assert(!overlay.includes('camera.hasCameraOnBothSides) return'));
  assert(capture.includes('property bool canStopVideo: startRecordTimer.running || captureView.recording'));
  assert(/border\.color: "#ff3b30"\s*\n\s*visible: captureView\.recording/.test(capture));
  console.log('Video flip and recording shutter checks passed.');
}

// A lagging viewfinder asks for a lower frame rate; photo requests keep theirs.
assert(bridge.includes('#define PREVIEW_RATE_SLOW_MS 250'));
assert(bridge.includes('const int32_t *fps_range = !still && context->rate_low ? context->low_fps_range'));
assert(/preview_rate_step\(&context, session, &preview_callbacks, request, focus_request,\s+characteristics\);\s+preview_gain_step\(&gain, &context, session, &preview_callbacks, request, focus_request,\s+characteristics, video\.state == PREVIEW_VIDEO_RECORDING,\s+video\.session_spent \|\| quit\);\s+sfos_camera2_sleep_10_ms\(\);/.test(bridge));
assert(bridge.includes('latency_ms * 4 > context->rate_entry_latency_ms * 3'));
assert(!bridge.includes('PROCAM_PREVIEW_USAGE') && !bridge.includes('PROCAM_STILL_USAGE'));
console.log('Viewfinder frame rate checks passed.');

// The gallery thumbnail shows the model's newest entry itself: no list
// that can lose its place when the deck collapses on a mode change.
{
  const thumbnail=read('src/capture/GalleryThumbnail.qml');
  const model=read('src/capturemodel.cpp');
  assert(!/\bListView\s*\{/.test(thumbnail));
  assert(thumbnail.includes('source: root.captureModel ? root.captureModel.newestUrl : ""'));
  assert(thumbnail.includes('sourceSize.width: Theme.itemSizeMedium'));
  assert(read('src/capturemodel.h').includes('Q_PROPERTY(QUrl newestUrl READ newestUrl NOTIFY newestChanged)'));
  for (const signal of ['rowsInserted', 'rowsRemoved', 'modelReset']) {
    assert(model.includes('connect(this, &QAbstractItemModel::' + signal + ', this, &CaptureModel::updateNewest);'));
  }
  assert(read('src/settings/SettingsOverlay.qml').includes('width: Math.max(0, Math.min(Theme.itemSizeMedium,'));
  console.log('Gallery thumbnail checks passed.');
}

// 60 fps, 120 fps and slow-motion video: the bitrate follows the frame rate, the
// camera service's slow-motion switch is never left on, and slow motion
// stretches the frame times without a sound track.
{
  const settings=read('src/settings.qml');
  const body=settings.match(/function camera2VideoBitrate\(resolution, codec, scale, frameRate\) \{([\s\S]*?)\n    \}/)[1];
  const bitrate=new Function('resolution','codec','scale','frameRate',body);
  assert.strictEqual(bitrate('1080p','avc',1,'30'),20000000);
  assert.strictEqual(bitrate('1080p','avc',1,undefined),20000000);
  assert.strictEqual(bitrate('1080p','avc',1,'60'),30000000);
  assert.strictEqual(bitrate('1080p','hevc',1,'60'),21000000);
  assert.strictEqual(bitrate('1080p','avc',1,'slow'),60000000);
  assert.strictEqual(bitrate('1080p','hevc',0.5,'slow'),21000000);
  assert.strictEqual(bitrate('2160p','avc',1,'60'),60000000);
  const app=read('camera.qml');
  assert.strictEqual(bitrate('1080p','avc',1,'120'),45000000);
  assert.strictEqual(bitrate('1080p','hevc',1,'120'),31500000);
  // 720p: 12 Mbit/s, with the same frame-rate factors.
  assert.strictEqual(bitrate('720p','avc',1,'30'),12000000);
  assert.strictEqual(bitrate('720p','avc',1,'120'),27000000);
  assert.strictEqual(bitrate('720p','hevc',1,'slow'),25200000);
  assert(settings.includes(': resolution === "720p" ? Qt.size(1280, 720)'));
  assert(read('src/declarativecameraextensions.cpp').includes('{ "720p", QSize(1280, 720) },'));
  assert(read('src/declarativecameraextensions.cpp').includes(': resolution == QLatin1String("720p") ? QList<QSize>{ QSize(1280, 720) }'));
  // 120 fps with sound: recorded at 120, played as recorded (no
  // playback rate, so the recorder keeps the audio track).
  assert(app.includes('videoFrameRate: videoFrameRateMode === "slow" || videoFrameRateMode === "120" ? 120\n                        : videoFrameRateMode === "60" ? 60 : 30'));
  const extensions=read('src/declarativecameraextensions.cpp');
  assert(extensions.includes('rates << QStringLiteral("120") << QStringLiteral("slow");'));
  assert(app.includes('videoPlaybackFrameRate: videoFrameRateMode === "slow" ? 30 : 0'));
  const common=read('sfos-camera2-bridge/android/camera2_common.c');
  assert(common.includes('#define MTK_SMVR_BATCH_ENABLE_PROPERTY "vendor.debug.smvrb.enable"'));
  assert(common.includes('strcmp(supported, "1") != 0'));
  const preview=read('sfos-camera2-bridge/android/preview.c');
  // Cleared before every session, at the first frame, and on every way out.
  assert(/sfos_camera2_high_speed_video_end\(\);\n    if \(g_preview_video\.width > 0/.test(preview));
  assert(/if \(video\.high_speed_switch &&\s+\(atomic_load_explicit\(&context\.results_seen, memory_order_acquire\) \|\|/.test(preview));
  assert(preview.includes('cleanup:\n    if (video.high_speed_switch) sfos_camera2_high_speed_video_end();'));
  assert(preview.includes('context.viewfinder_gap_ns = 1000000000LL / 30 - 4000000;'));
  const record=read('sfos-camera2-bridge/android/video_record.c');
  assert(record.includes('cleanup:\n    if (high_speed_switch) sfos_camera2_high_speed_video_end();'));
  const recorder=read('sfos-camera2-bridge/android/recorder.c');
  assert(recorder.includes('if (config->audio_channels > 0 && !recorder_slow_motion(config)) {'));
  assert(recorder.includes('+ (info->presentationTimeUs - track->first_us) * recorder->config.fps\n                  / recorder->config.playback_fps;'));
  // A high-speed session never goes back to viewfinder-only requests after
  // a recording (the camera's slow-motion pipe stalls): it stops, ends, and
  // the app starts a new one.
  const stop=preview.slice(preview.indexOf('static void preview_video_stop('), preview.indexOf('static void preview_video_finish('));
  assert(/if \(video->high_speed\) \{\s+video->session_spent = true;\s+if \(session\) ACameraCaptureSession_stopRepeating\(session\);\s+\} else \{\s+ACaptureRequest_removeTarget/.test(stop));
  assert(preview.includes('if (!video->closing && !video->session_spent) preview_video_prepare(video);'));
  assert(/if \(video\.session_spent && video\.state == PREVIEW_VIDEO_IDLE && !quit\) \{[^}]*quit = true;/.test(preview));
  assert(preview.includes('if (video.session_spent) continue;'));
  const viewfinder=read('src/camera2preview.cpp');
  assert(/if \(m_videoStreamFrameRate > 30\) \{[^}]*QTimer::singleShot\(0, this, \[this\]\(\) \{ restart\(\); \}\);/.test(viewfinder));
  // The camera's own exposure has next to no gain in the high-speed modes:
  // the bridge takes over when the viewfinder stays dark, with the app's
  // manual exposure still first and photo requests left alone.
  assert(/if \(!still && sensor_sensitivity == 0 && exposure_time_ns == 0 &&\s+context->gain_sensitivity > 0 && context->gain_exposure_time_ns > 0\) \{\s+sensor_sensitivity = context->gain_sensitivity;/.test(preview));
  assert(preview.includes('sfos_camera2_set_manual_sensor(metadata, request, sensor_sensitivity, exposure_time_ns);'));
  const gainStep=preview.slice(preview.indexOf('static void preview_gain_step('), preview.indexOf('static void preview_status_json('));
  assert(/if \(!gain->active \|\| !session \|\| spent\) return;/.test(gainStep));
  assert(/if \(context->sensor_sensitivity != 0 \|\| context->exposure_time_ns != 0\) \{[^}]*context->gain_sensitivity = 0;/.test(gainStep));
  assert(gainStep.includes('if (now - gain->dark_since_ms < PREVIEW_GAIN_DARK_MS) return;'));
  assert(gainStep.includes('if (manual && product < gain->product_taken / PREVIEW_GAIN_RELEASE) {'));
  assert(gainStep.includes('const double most = recording ? 1.41 : 2.0;'));
  assert(preview.includes('gain->iso_max = range[1] < PREVIEW_GAIN_ISO_MAX ? range[1] : PREVIEW_GAIN_ISO_MAX;'));
  assert(preview.includes('preview_gain_init(&gain, characteristics, video.config.fps);'));
  // The viewfinder reader is deleted only when no frame callback is in it
  // (AImageReader_delete() waits for the callback thread with its lock held).
  assert(/atomic_fetch_add_explicit\(&context->image_callbacks, 1, memory_order_acq_rel\);\s+if \(!atomic_load_explicit\(&context->closing, memory_order_acquire\)\) \{\s+preview_image_frame\(context, reader\);/.test(preview));
  assert(/atomic_store_explicit\(&context\.closing, 1, memory_order_release\);\s+for \(int waited = 0; waited < 300 &&\s+atomic_load_explicit\(&context\.image_callbacks, memory_order_acquire\) > 0; \+\+waited\) \{\s+sfos_camera2_sleep_10_ms\(\);\s+\}\s+AImageReader_setImageListener\(reader, NULL\);\s+AImageReader_delete\(reader\);/.test(preview));
  // The encoder is held to its bitrate: its output is measured a second at
  // a time and the request lowered (never raised above the target).
  const recorderSource=read('sfos-camera2-bridge/android/recorder.c');
  const rateStep=recorderSource.slice(recorderSource.indexOf('static void recorder_rate_step('), recorderSource.indexOf('static int recorder_sample('));
  assert(rateStep.includes('if (span_us < RECORDER_RATE_WINDOW_US) return;'));
  assert(rateStep.includes('if (ratio > 1.1 || (ratio < 0.8 && recorder->rate_requested < target)) wanted /= ratio;'));
  assert(/if \(wanted > target\) wanted = target;\s+if \(wanted < target \/ 4\) wanted = target \/ 4;/.test(rateStep));
  assert(rateStep.includes('AMediaFormat_setInt32(parameters, "video-bitrate", (int32_t)wanted);'));
  assert(recorderSource.includes('if (track == &recorder->video) recorder_rate_step(recorder, info);'));
  // No stabilization in the slow-motion pipeline (60 fps, slow motion):
  // the chip shows it off and says so; the setting is kept for 30 fps.
  const overlayFps=read('src/settings/SettingsOverlay.qml');
  assert(overlayFps.includes('captureView.camera2Viewfinder.videoFrameRateMode !== "30"'));
  assert(overlayFps.includes('readonly property bool on: Settings.global.videoStabilization && !unavailable'));
  assert(overlayFps.includes('videoNotice.show(overlay.videoStabilizationUnavailableText())'));
  console.log('High frame rate video checks passed.');
}
