/* Dedicated box-art conversion worker.
 * It is used only when createImageBitmap and OffscreenCanvas.convertToBlob
 * are available. Older Tizen WebViews use the DOM Canvas fallback in utils.js.
 */
(function() {
  var supported = typeof createImageBitmap === 'function' &&
    typeof OffscreenCanvas === 'function' &&
    typeof OffscreenCanvas.prototype.convertToBlob === 'function';

  self.postMessage({ type: 'ready', supported: supported });
  if (!supported) return;

  function createCanonicalJpeg(blob, options) {
    return createImageBitmap(blob).then(function(bitmap) {
      var sourceWidth = bitmap.width;
      var sourceHeight = bitmap.height;
      if (!sourceWidth || !sourceHeight) {
        if (bitmap && typeof bitmap.close === 'function') bitmap.close();
        return null;
      }
      try {

        var sourceX = 0;
        var sourceY = 0;
        var sourceCropWidth = sourceWidth;
        var sourceCropHeight = sourceHeight;
        var sourceAspectRatio = sourceWidth / sourceHeight;

        if (sourceAspectRatio > options.aspectRatio) {
          sourceCropWidth = Math.round(sourceHeight * options.aspectRatio);
          sourceX = Math.floor((sourceWidth - sourceCropWidth) / 2);
        } else if (sourceAspectRatio < options.aspectRatio) {
          sourceCropHeight = Math.round(sourceWidth / options.aspectRatio);
          sourceY = Math.floor((sourceHeight - sourceCropHeight) / 2);
        }

        var scale = Math.min(
          1,
          options.maxWidth / sourceCropWidth,
          options.maxHeight / sourceCropHeight
        );
        var width = Math.max(1, Math.round(sourceCropWidth * scale));
        var height = Math.max(1, Math.round(sourceCropHeight * scale));
        var canvas = new OffscreenCanvas(width, height);
        var context = canvas.getContext('2d');
        if (!context) {
          if (bitmap && typeof bitmap.close === 'function') bitmap.close();
          return null;
        }

        function encodeAtCurrentSize() {
          canvas.width = width;
          canvas.height = height;
          context = canvas.getContext('2d');
          if (!context) return Promise.resolve(null);
          context.drawImage(
            bitmap,
            sourceX, sourceY, sourceCropWidth, sourceCropHeight,
            0, 0, width, height
          );

          var quality = 0.85;
          function tryQuality() {
            if (quality < options.minQuality - 0.001) return Promise.resolve(null);
            var currentQuality = quality;
            quality -= options.qualityStep;
            return canvas.convertToBlob({
              type: 'image/jpeg',
              quality: currentQuality
            }).then(function(jpegBlob) {
              if (jpegBlob && jpegBlob.size <= options.maxFileSize) return jpegBlob;
              return tryQuality();
            });
          }
          return tryQuality();
        }

        function encodeUntilWithinLimit() {
          return encodeAtCurrentSize().then(function(jpegBlob) {
            if (jpegBlob) return jpegBlob;
            if (width <= options.minWidth || height <= options.minHeight) return null;
            width = Math.max(1, Math.round(width * options.scaleStep));
            height = Math.max(1, Math.round(height * options.scaleStep));
            return encodeUntilWithinLimit();
          });
        }

        return encodeUntilWithinLimit().then(function(jpegBlob) {
          if (bitmap && typeof bitmap.close === 'function') bitmap.close();
          return jpegBlob;
        }, function(error) {
          if (bitmap && typeof bitmap.close === 'function') bitmap.close();
          throw error;
        });
      } catch (error) {
        if (bitmap && typeof bitmap.close === 'function') bitmap.close();
        throw error;
      }
    });
  }

  self.onmessage = function(event) {
    var message = event && event.data;
    if (!message || message.type !== 'process' || !message.blob) return;

    createCanonicalJpeg(message.blob, message.options).then(function(jpegBlob) {
      self.postMessage({ type: 'result', id: message.id, blob: jpegBlob });
    }).catch(function(error) {
      self.postMessage({
        type: 'error',
        id: message.id,
        message: error && error.message ? error.message : String(error)
      });
    });
  };
})();
