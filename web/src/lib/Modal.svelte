<script>
  export let show = false;
  export let title = 'Konfirmasi';
  export let message = '';
  export let onConfirm = () => {};
  export let onCancel = () => {};
</script>

{#if show}
<div class="fixed inset-0 z-50 flex items-center justify-center bg-black bg-opacity-50 transition-opacity">
  <div class="bg-white rounded-lg shadow-xl p-6 w-96 transform transition-all scale-100">
    <h3 class="text-lg font-semibold text-gray-900 mb-4">{title}</h3>
    <p class="text-gray-600 mb-6">{message}</p>
    <div class="flex justify-end space-x-3">
      <button on:click={onCancel} class="px-4 py-2 bg-gray-200 text-gray-800 rounded hover:bg-gray-300 transition">Batal</button>
      <button on:click={onConfirm} class="px-4 py-2 bg-red-600 text-white rounded hover:bg-red-700 transition">Ya, Reset</button>
    </div>
  </div>
</div>
{/if}
