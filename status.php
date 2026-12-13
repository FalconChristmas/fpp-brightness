

<script type='text/javascript'>
function sliderAdjusted() {
    var slider = document.getElementById("brightnessSlider");
    var output = document.getElementById("currentSliderValue");
    var val = slider.value;
    output.innerHTML = "Current brightness: " + val; // Display the default slider value
    
    var URL = "/api/plugin-apis/Brightness/" + val;
    $.get(URL);
}
function onLoadGetBrightness() {
    var URL = "/api/plugin-apis/Brightness";
    $.get(URL, function (data, status){
          var slider = document.getElementById("brightnessSlider");
          var output = document.getElementById("currentSliderValue");
          slider.value = data;
          output.innerHTML = "Current brightness: " + data;
    });
}
var brightnessModelNames = [];
// The same comparison the plugin makes: case, and space vs '_' (xLights
// uploads spaces as '_'), do not matter.
function brightnessNameKey(name) {
    return name.trim().replace(/[ \/]/g, '_').toLowerCase();
}
function brightnessIsPattern(entry) {
    return /[*?]/.test(entry);
}
function brightnessModelEntries(setting) {
    return (setting || '').split(',').map(function (e) { return e.trim(); }).filter(function (e) { return e != ''; });
}
// fppd's own copy of the setting: FPP's settings API trims quote characters
// off both ends, which would change a name such as Tree 12".
function getBrightnessExcludeSetting() {
    return $.getJSON('api/plugin-apis/BrightnessExcludes').then(function (info) {
        return (info && typeof info.setting === 'string') ? info.setting : '';
    }, function () {
        return $.getJSON('api/plugin/fpp-brightness/settings/BrightnessExcludeModels').then(function (d) {
            return (d && typeof d.BrightnessExcludeModels === 'string') ? d.BrightnessExcludeModels : '';
        }, function () { return $.Deferred().resolve(''); });
    });
}
function loadBrightnessModels() {
    $.when(
        $.ajax({ url: 'api/configfile/model-overlays.json', dataType: 'json' }).then(function (d) { return d; }, function () { return $.Deferred().resolve({}); }),
        getBrightnessExcludeSetting()
    ).done(function (overlays, setting) {
        var models = (overlays && Array.isArray(overlays.models)) ? overlays.models : [];
        var seen = Object.create(null);
        brightnessModelNames = [];
        models.forEach(function (m) {
            if (!m || typeof m.Name !== 'string' || !(m.Type === undefined || m.Type === 'Channel')) return;
            var name = m.Name.replace(/\//g, '_').trim();
            if (name == '' || seen[name]) return;
            seen[name] = true;
            brightnessModelNames.push(name);
        });
        brightnessModelNames.sort(function (a, b) { return a.localeCompare(b, undefined, { sensitivity: 'base' }); });

        var entries = brightnessModelEntries(setting);
        // An entry that is a model's name ticks that model, even if the name
        // has * or ? in it; everything else goes in the wildcard box.
        var tickedKeys = Object.create(null);
        entries.forEach(function (e) {
            tickedKeys[brightnessNameKey(e)] = true;
        });
        var modelKeys = Object.create(null);
        var list = $('#brightnessModelList').empty();
        if (brightnessModelNames.length == 0) {
            list.text('This FPP has no Pixel Overlay Models. Upload Models from xLights FPP Connect to pick from them here.');
        }
        brightnessModelNames.forEach(function (name, i) {
            var key = brightnessNameKey(name);
            modelKeys[key] = true;
            var row = $('<label class="brightnessModelRow d-flex align-items-center gap-2 fw-normal py-1 m-0"></label>').attr('data-key', key);
            var cb = $('<input type="checkbox" class="brightnessModelCheck form-check-input flex-shrink-0 m-0">').val(name)
                .prop('checked', tickedKeys[key] === true);
            row.append(cb).append($('<span></span>').text(name));
            list.append(row);
        });
        $('#brightnessModelPatterns').val(entries.filter(function (e) {
            return !modelKeys[brightnessNameKey(e)];
        }).join(', '));
        filterBrightnessModels();
    }).fail(function () {
        $('#brightnessModelList').text('Could not load the models.');
    });
}
function filterBrightnessModels() {
    var f = brightnessNameKey($('#brightnessModelFilter').val());
    $('.brightnessModelRow').each(function () {
        $(this).toggleClass('d-none', $(this).attr('data-key').indexOf(f) == -1);
    });
}
function saveBrightnessModels() {
    var entries = [];
    var keys = Object.create(null);
    function add(e) {
        var key = brightnessNameKey(e);
        if (!keys[key]) {
            keys[key] = true;
            entries.push(e);
        }
    }
    $('.brightnessModelCheck:checked').each(function () { add($(this).val()); });
    brightnessModelEntries($('#brightnessModelPatterns').val()).forEach(add);
    if (entries.some(function (e) { return e.indexOf(',') != -1; })) {
        DialogError('Excluded Models', 'Model names containing a comma cannot be excluded.');
        return;
    }
    // The same request SetPluginSetting() makes, so the message can say
    // "Excluded models" rather than the setting's internal name.
    $.ajax({
        url: 'api/plugin/fpp-brightness/settings/BrightnessExcludeModels',
        data: entries.join(','),
        method: 'PUT',
        timeout: 120000
    }).done(function () {
        $.jGrowl('Excluded models saved.', { themeState: 'success' });
        // fppd picks the setting file change up on its own; give it a moment.
        setTimeout(loadBrightnessExcludeStatus, 1500);
    }).fail(function () {
        DialogError('Excluded Models', 'Failed to save the excluded models.');
    });
}
function loadBrightnessExcludeStatus() {
    $.getJSON('api/plugin-apis/BrightnessExcludes').done(function (info) {
        var div = $('#brightnessExcludeStatus').empty();
        var entries = (info && info.entries) ? info.entries : [];
        if (entries.length == 0) {
            div.text('No models excluded.');
            return;
        }
        // One row per entry; a wildcard can match dozens of models, so those
        // are listed in a closed <details>.
        var table = $('<table class="table table-sm"><thead><tr><th>Entry</th><th>Matches</th></tr></thead><tbody></tbody></table>');
        var body = table.find('tbody');
        function channels(m) {
            var end = m.startChannel + m.channelCount - 1;
            return end == m.startChannel ? 'channel ' + m.startChannel : 'channels ' + m.startChannel + '-' + end;
        }
        entries.forEach(function (e) {
            var cell = $('<td class="text-break"></td>');
            if (e.models.length == 0) {
                var msg = !info.modelsFound ? 'No Pixel Overlay Models on this FPP'
                    : brightnessIsPattern(e.entry) ? 'No model matches yet' : 'No model with this name';
                cell.addClass(brightnessIsPattern(e.entry) && info.modelsFound ? 'text-muted' : 'text-danger').text(msg);
            } else if (e.models.length == 1) {
                cell.text(e.models[0].name + ' (' + channels(e.models[0]) + ')');
            } else {
                var details = $('<details></details>').append($('<summary></summary>').text(e.models.length + ' models'));
                var ul = $('<ul class="mb-0"></ul>');
                e.models.forEach(function (m) {
                    ul.append($('<li></li>').text(m.name + ' (' + channels(m) + ')'));
                });
                cell.append(details.append(ul));
            }
            body.append($('<tr></tr>').append($('<td class="text-break"></td>').text(e.entry)).append(cell));
        });
        div.append($('<div class="table-responsive"></div>').append(table));
        (info.warnings || []).forEach(function (w) {
            div.append($('<div class="text-danger"></div>').text(w));
        });
    }).fail(function () {
        $('#brightnessExcludeStatus').text('Could not ask FPP which models are excluded. Is fppd running?');
    });
}
$(document).ready(function() {onLoadGetBrightness(); loadBrightnessModels(); loadBrightnessExcludeStatus();});
</script>
<style>
.brightnessModelScroll {
  max-height: 20rem; /* scroll a long model list instead of growing the page */
}

.slidecontainer {
  width: 100%; /* Width of the outside container */
}

/* The slider itself */
.slider {
  -webkit-appearance: none;  /* Override default CSS styles */
  appearance: none;
  width: 80%; /* Full-width */
  height: 25px; /* Specified height */
  background: #d3d3d3; /* Grey background */
  outline: none; /* Remove outline */
  opacity: 0.7; /* Set transparency (for mouse-over effects on hover) */
  -webkit-transition: .2s; /* 0.2 seconds transition on hover */
  transition: opacity .2s;
}

/* FPP10 dark mode only — base/light (and FPP9) rendering left unchanged. */
[data-bs-theme="dark"] .slider { background: var(--bs-secondary-bg); }

/* Mouse-over effects */
.slider:hover {
  opacity: 1; /* Fully shown on mouse-over */
}

/* The slider handle (use -webkit- (Chrome, Opera, Safari, Edge) and -moz- (Firefox) to override default look) */
.slider::-webkit-slider-thumb {
  -webkit-appearance: none; /* Override default look */
  appearance: none;
  width: 25px; /* Set a specific slider handle width */
  height: 25px; /* Slider handle height */
  background: #4CAF50; /* Green background */
  cursor: pointer; /* Cursor on hover */
}

.slider::-moz-range-thumb {
  width: 25px; /* Set a specific slider handle width */
  height: 25px; /* Slider handle height */
  background: #4CAF50; /* Green background */
  cursor: pointer; /* Cursor on hover */
}
</style>


<div id="global" class="settings">
<h2>Brightness Plugin</h2>
<div class="container-fluid settingsTable settingsGroupTable">
<div class="row"><div id="currentSliderValue" class="col-md">Current brightness: 100</div></div>
<div class="row"><div class="col-md"><input type="range" min="0" max="200" value="100" class="slider" id="brightnessSlider" oninput="sliderAdjusted()" ></div></div>
<div class="row"><div class="col-auto">Exclude Ranges: </div><div class="col-auto"><? PrintSettingTextSaved("BrightnessExcludeRanges", 0, 0, 128, 64, "fpp-brightness"); ?></div></div>
<div class="row"><div class="col-md">Exclude ranges are 1-based channel numbers separated by commas, e.g. 1-512,1000. Brightness is not applied to these channels.</div></div>
<div class="row"><div class="col-md">They can also be changed with the FPP commands "Brightness Exclude Set", "Brightness Exclude Add" and "Brightness Exclude Remove", e.g. from a playlist. Those changes are saved here, so they last through an fppd restart. Reload this page to see the current list.</div></div>
<div class="row mt-3"><div class="col-md"><h3>Excluded Models</h3>
Ticked models, and any model matching a name or wildcard below, are left at their sequenced levels: use this for channels that are not light levels, such as moving heads, whose pan and tilt would move if they were dimmed.
The models are this FPP's Pixel Overlay Models (upload Models from xLights FPP Connect). Their channels are looked up when FPP starts and whenever this list changes, so the exclusions follow a model when xLights moves it, as long as Models are uploaded again after the layout changes: until then the old channels stay excluded.
Model groups and submodels are not matched. On a MultiSync remote, set the list on the remote itself: only the brightness level is sent to remotes.</div></div>
<div class="row mt-2"><div class="col-12 col-sm-6 col-lg-3"><input type="text" id="brightnessModelFilter" class="form-control form-control-sm" placeholder="Filter models" oninput="filterBrightnessModels()"></div></div>
<div class="row mt-1"><div class="col-12 col-lg-6"><div id="brightnessModelList" class="brightnessModelScroll overflow-auto border rounded p-2">Loading models...</div></div></div>
<div class="row mt-2"><div class="col-auto">Other names or wildcards: </div><div class="col-12 col-md col-lg-5"><input type="text" id="brightnessModelPatterns" class="form-control form-control-sm" maxlength="1024" placeholder="e.g. MovingHead*, Spot_?"></div></div>
<div class="row"><div class="col-md"><small>Comma-separated. * matches any characters and ? any one. Upper and lower case, and a space or an underscore, are treated the same (xLights uploads spaces as underscores). A wildcard also picks up models added later.</small></div></div>
<div class="row mt-2"><div class="col-md"><input type="button" class="buttons btn-success" value="Save Excluded Models" onclick="saveBrightnessModels()"></div></div>
<div class="row mt-3"><div class="col-md"><b>Currently excluded by FPP:</b><div id="brightnessExcludeStatus"></div></div></div>
<div class="row"><div class="col-md">The Brightness plugin also provides a REST api and MQTT api for controlling the brightness.</div></div>
<div class="row"><div class="col-md">For REST, use a URL like http://{ip}/api/plugin-apis/Brightness/100 to set the brightness to 100.</div></div>
<div class="row"><div class="col-md">For MQTT, the sub-topic is "/Brightness" and the payload would be the brightness.</div></div>
<div class="row"><div class="col-md">If FPP is running in Player mode with Multisync enabled, changes to the FPP device's brightness will also be sent to all the remotes that also have the Brightness plugin installed.</div></div>
</div>
</div>
